#include "clifetch.h"

#include <QDir>
#include <QEventLoop>
#include <QFile>

#include "cachepass.h"
#include "clicatalog.h"
#include "config.h"
#include "recorder.h"
#include "singleinstance.h"
#include "syncbridge.h"

namespace cli {

using chitra::CacheTier;
using chitra::SingleInstance;
using chitra::query::CachedFile;

namespace {

QJsonObject error(const QString &reason) {
    return {{QStringLiteral("error"), reason}};
}

// Nobody could be asked, or nobody answered: asking for the next one is no use.
QJsonObject silence(const QString &reason) {
    return {{QStringLiteral("error"), reason}, {QStringLiteral("silent"), true}};
}

// What chitra-sync answers each request with when the session ends (LINK_NO_SESSION), just before
// it says so for all.
constexpr QLatin1String kNoSession("offline or signed out of iCloud");

// ICloudSource's word for a library folder that can't hold chitra-sync: no file locks or no sockets.
constexpr QLatin1String kNotLockable("library_not_lockable");

constexpr QLatin1String kOpenChitra("open Chitra on the computer that has this library");

} // namespace

QString whyNoSession(const QString &authState) {
    if (authState == QLatin1String("needs_login"))
        return QStringLiteral("not signed in to iCloud: %1 and sign in").arg(kOpenChitra);
    if (authState == QLatin1String("session_expired"))
        return QStringLiteral("the iCloud sign-in has expired: %1 and sign in again").arg(kOpenChitra);
    if (authState == QLatin1String("needs_2fa"))
        return QStringLiteral("iCloud asks for a verification code: %1 and sign in again").arg(kOpenChitra);
    if (authState == QLatin1String("adp_blocked"))
        return QStringLiteral("Advanced Data Protection blocks access to iCloud: %1, which says what to change")
            .arg(kOpenChitra);
    if (authState == QLatin1String("account_mismatch"))
        return QStringLiteral("the library belongs to another Apple Account than the one signed in: %1").arg(kOpenChitra);
    if (authState == QLatin1String("sidecar_missing"))
        return QStringLiteral("chitra-sync could not be started: reinstall Chitra or check CHITRA_SYNC_BIN");
    if (authState == kNotLockable)
        return QStringLiteral("the library's folder can't be shared between Chitra's programs, because its file system "
                              "has no file locks or no sockets: Chitra can't sync or download there");
    if (authState == QLatin1String("offline"))
        return QStringLiteral("iCloud could not be reached, or chitra-sync stopped");
    return QStringLiteral("iCloud can't be used now (%1): %2").arg(authState, kOpenChitra);
}

Fetcher::Fetcher(const chitra::Backend::Options &paths, bool makeWay) : m_paths(paths), m_makeWay(makeWay) {
    // As the app does it: soon after a download, not for every one.
    m_cacheLimit.setSingleShot(true);
    m_cacheLimit.setInterval(3000);
    connect(&m_cacheLimit, &QTimer::timeout, this, &Fetcher::keepCacheLimit);
}

Fetcher::~Fetcher() {
    if (m_source)
        disconnect(m_source.get(), nullptr, this, nullptr);
    m_source.reset(); // stops chitra-sync and waits for it
    if (m_cacheLimit.isActive())
        keepCacheLimit();
}

void Fetcher::download(const CachedFile &file, CacheTier tier, const Answer &answer) {
    request({file, tier, [answer](const QJsonObject &reply) { answer(reply.value(QStringLiteral("error")).toString()); }});
}

QJsonObject Fetcher::link(const CachedFile &file, int timeoutSec, bool *answered) {
    QEventLoop loop;
    QJsonObject reply = silence(QStringLiteral("timed out waiting for iCloud"));
    bool done = false;
    request({file, std::nullopt, [&](const QJsonObject &link) {
                 done = true;
                 reply = link;
                 loop.quit();
             }});
    QTimer::singleShot(timeoutSec * 1000, &loop, &QEventLoop::quit);
    loop.exec();
    if (!done)
        forget();
    *answered = !reply.contains(QStringLiteral("silent"));
    reply.remove(QStringLiteral("silent"));
    return reply;
}

void Fetcher::forget() {
    m_waiting.clear();
    for (const Request &request : std::exchange(m_sent, {})) {
        if (request.tier)
            m_source->cancelAssetRequests({request.file.id}, *request.tier);
    }
}

void Fetcher::keep(const QString &path) {
    m_kept.insert(QDir(QDir(m_paths.cacheDir).canonicalPath()).relativeFilePath(path));
}

void Fetcher::request(const Request &request) {
    if (m_state == State::None)
        start();
    m_waiting << request;
    // From the event loop: an answer must not come before the caller waits for it.
    QMetaObject::invokeMethod(this, &Fetcher::sendWaiting, Qt::QueuedConnection);
}

void Fetcher::start() {
    if (!m_paths.autoStartICloud)
        return fail(QStringLiteral("CHITRA_OFFLINE is set"));
    // iCloud has refused the saved sign-in: nobody but the app asks it again. chitra-sync's marker holds the auth state.
    if (QFile marker(QDir(m_paths.dataDir).filePath(QStringLiteral("sign-in-needed"))); marker.open(QIODevice::ReadOnly))
        return fail(whyNoSession(QString::fromLatin1(marker.readAll().trimmed())));
    m_db = std::make_unique<chitra::CatalogDb>(QDir(m_paths.dataDir).filePath(QStringLiteral("catalog.db")));
    if (QString why; !m_db->openReadOnly(&why)) // also: only a catalog chitra-sync has nothing to migrate in
        return fail(why);
    m_cache = std::make_unique<chitra::CacheManager>(m_db.get(), m_paths.cacheDir);
    m_source = std::make_unique<chitra::ICloudSource>(m_db.get(), m_cache.get(), m_paths.sessionDir, m_paths.syncExecutable);
    m_source->setDownloadsOnly();
    m_source->setRecord(chitra::rec::configured(m_paths.configPath));
    connect(m_source.get(), &chitra::ICloudSource::authRequired, this, &Fetcher::authChanged);
    connect(m_source.get(), &chitra::ICloudSource::assetReady, this,
            [this](const QString &source, const QString &id, CacheTier tier) {
                if (!m_cacheLimit.isActive())
                    m_cacheLimit.start();
                ended([&](const Request &r) { return r.tier == tier && r.file.id == id && r.file.source == source; }, {});
            });
    connect(m_source.get(), &chitra::ICloudSource::assetFailed, this,
            [this](const QString &source, const QString &id, CacheTier tier, const QString &reason) {
                if (reason == kNoSession)
                    return sessionEnded();
                ended([&](const Request &r) { return r.tier == tier && r.file.id == id && r.file.source == source; },
                      error(reason));
            });
    connect(m_source.get(), &chitra::ICloudSource::assetLink, this, [this](int request, const QJsonObject &link) {
        if (link.value(QStringLiteral("error")) == kNoSession)
            return sessionEnded();
        ended([&](const Request &r) { return !r.tier && r.linkId == request; }, link);
    });
    m_state = State::Resuming;
    m_source->start();
}

void Fetcher::authChanged(const QString &state) {
    if (state == QLatin1String("resuming"))
        return;
    if (state != QLatin1String("authenticated")) {
        m_notShareable = state == kNotLockable;
        fail(whyNoSession(state));
    } else if (m_state == State::Resuming) {
        m_state = State::Ready;
        sendWaiting();
    }
}

void Fetcher::sendWaiting() {
    if (m_state == State::Failed) {
        for (const Request &request : std::exchange(m_waiting, {}))
            request.answer(silence(m_reason));
    }
    while (m_state == State::Ready && !m_waiting.isEmpty()) {
        Request request = m_waiting.takeFirst();
        const CachedFile &file = request.file;
        // Hidden or deleted since it was looked up. (Whoever gets the answer looks again.)
        if (!m_db->mayLeaveApp(file.source, file.id)) {
            request.answer(error(QStringLiteral("no such photo")));
            continue;
        }
        if (!request.tier && file.source != QLatin1String("icloud")) {
            request.answer(error(QStringLiteral("not something Chitra can make a link for")));
            continue;
        }
        if (request.tier) {
            m_source->requestForExport(file.id, *request.tier, m_makeWay && request.tier == CacheTier::Display);
        } else if (request.linkId = m_source->requestLink(file.id); request.linkId == 0) {
            request.answer(error(QStringLiteral("chitra-sync can't make links")));
            continue;
        }
        m_sent << request;
    }
}

void Fetcher::ended(const std::function<bool(const Request &)> &which, const QJsonObject &answer) {
    for (qsizetype i = 0; i < m_sent.size(); ++i) {
        if (!which(m_sent.at(i)))
            continue;
        const Request request = m_sent.takeAt(i);
        request.answer(answer);
        break;
    }
}

void Fetcher::sessionEnded() {
    fail(QStringLiteral("%1: %2").arg(kNoSession, kOpenChitra));
}

// Everything asked for, now and later in this request, gets the same reason: nothing is tried again.
void Fetcher::fail(const QString &reason) {
    if (m_state == State::Failed)
        return;
    m_state = State::Failed;
    m_reason = reason;
    for (const Request &request : std::exchange(m_sent, {}))
        request.answer(silence(reason));
    sendWaiting();
}

void Fetcher::keepCacheLimit() {
    m_cacheLimit.stop();
    // The app does it, as chitra-sync tells it of each download. Without a session bus it can't be
    // seen, and a second pass is harmless: under the limit it removes nothing.
    if (SingleInstance::isRunning())
        return;
    QString error;
    const chitra::config::Values config = chitra::config::resolve(chitra::config::readText(m_paths.configPath, &error));
    if (!error.isEmpty() || config.readFailed)
        return; // the user's limit isn't known; the app's next pass says so
    chitra::CatalogDb db(m_db->dbPath());
    if (!db.open())
        return;
    chitra::CacheManager cache(&db, m_paths.cacheDir);
    chitra::enforceCacheLimit(cache, db.dbPath(), m_paths.dataDir,
                              chitra::cachelimit::fixedBytes(config.value(QStringLiteral("cache.limit_gb"))), nullptr,
                              m_kept);
}

} // namespace cli
