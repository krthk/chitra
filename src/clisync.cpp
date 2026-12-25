#include "clisync.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QSettings>
#include <QTimer>

#include <ctime>
#include <functional>
#include <sys/stat.h>

#include "cachemanager.h"
#include "catalogdb.h"
#include "catalogquery.h"
#include "clicatalog.h"
#include "clifetch.h"
#include "detached.h"
#include "indexafterclose.h"
#include "processfd.h"
#include "processlock.h"
#include "syncbridge.h"
#include "syncserver.h"

namespace cli {

namespace {

using chitra::Backend;
using chitra::Fd;

constexpr int kGoOnMs = 10000; // takes about 0.2 s

Fd openLock(const QString &dataDir, int flags) {
    return Fd(::open(QFile::encodeName(QDir(dataDir).filePath(QStringLiteral("command-sync.lock"))).constData(),
                     flags | O_CLOEXEC, 0600));
}

// What keeps a sync from being any use, that is known without asking anybody.
QString whyNoSync(const Backend::Options &paths) {
    const QDir data(paths.dataDir);
    if (!paths.autoStartICloud)
        return QStringLiteral("offline");
    if (data.exists(QStringLiteral("library-removal"))) // chitra-sync's marker
        return QStringLiteral("removing");
    if (data.exists(QStringLiteral("sign-in-needed"))) // gone once the app has signed in
        return QStringLiteral("sign_in");
    if (QSettings(data.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat)
            .value(QStringLiteral("icloud/sync_paused"), false).toBool())
        return QStringLiteral("paused");
    return {};
}

// Not by a clock that has been set back since.
bool isRecent(qint64 epochSec) {
    const qint64 age = qint64(std::time(nullptr)) - epochSec;
    return age >= 0 && age < kSyncEverySec;
}

// Why the last attempt came to nothing, if that was a moment ago. Its lock is free: no other process is at it.
QString failedLately(const Fd &lock) {
    struct stat file{};
    char why[16];
    if (::fstat(lock.fd, &file) != 0 || !isRecent(file.st_mtime))
        return {};
    const ssize_t size = ::pread(lock.fd, why, sizeof why, 0);
    return size > 0 ? QString::fromLatin1(why, size) : QString();
}

void noteAttempt(const Fd &lock, const QString &why) {
    const QByteArray text = why.toLatin1();
    if (::ftruncate(lock.fd, 0) == 0)
        [[maybe_unused]] const ssize_t written = ::pwrite(lock.fd, text.constData(), size_t(text.size()), 0);
}

QString startIfDue(const Backend::Options &paths, std::optional<qint64> syncedMs) {
    if (syncedMs && isRecent(*syncedMs / 1000))
        return QStringLiteral("current");
    if (const QString why = whyNoSync(paths); !why.isEmpty())
        return why;
    if (const Fd lock = openLock(paths.dataDir, O_RDONLY); lock.fd >= 0) {
        if (chitra::lockHolder(lock.fd) != 0)
            return QStringLiteral("running");
        if (const QString why = failedLately(lock); !why.isEmpty())
            return why;
    }
    return startApp({QStringLiteral("sync"), QStringLiteral("--for-read")}) ? QStringLiteral("started") : QStringLiteral("failed");
}

QString ago(qint64 seconds) {
    const auto count = [](qint64 n, const char *one) {
        return QStringLiteral("%1 %2%3 ago").arg(n).arg(QLatin1String(one), n == 1 ? QString() : QStringLiteral("s"));
    };
    return seconds < 2 * 3600 ? count(seconds / 60, "minute")
        : seconds < 48 * 3600 ? count(seconds / 3600, "hour")
                              : count(seconds / 86400, "day");
}

// Why the library isn't up to date.
QString explain(const QString &reason) {
    if (reason == QLatin1String("offline"))
        return QStringLiteral("iCloud can't be reached, or CHITRA_OFFLINE is set");
    if (reason == QLatin1String("sign_in"))
        return QStringLiteral("iCloud needs you to sign in: open Chitra");
    if (reason == QLatin1String("paused"))
        return QStringLiteral("library updates are paused in Chitra");
    if (reason == QLatin1String("removing"))
        return QStringLiteral("the library is being removed from this computer");
    return QStringLiteral("the last sync failed");
}

struct Outcome {
    QString name = QStringLiteral("running"); // or "synced", "recent", or why not
    QString message;
    qint64 changed = 0, deleted = 0;
};

// Asks chitra-sync for one, and waits until it has ended or for timeoutSec (0: as long as it takes).
class SyncGuest {
public:
    explicit SyncGuest(const Backend::Options &paths)
        : m_db(QDir(paths.dataDir).filePath(QStringLiteral("catalog.db"))), m_cache(&m_db, paths.cacheDir),
          m_source(&m_db, &m_cache, paths.sessionDir, paths.syncExecutable) {}

    // accepted is called once chitra-sync syncs for this process, or had no need to.
    Outcome sync(int timeoutSec, const std::function<void()> &accepted) {
        QEventLoop loop;
        Outcome outcome;
        bool ended = false;
        const auto end = [&](const Outcome &how) {
            if (std::exchange(ended, true))
                return;
            outcome = how;
            loop.quit();
        };
        bool asked = false;
        QObject::connect(&m_source, &chitra::ICloudSource::authRequired, &loop, [&](const QString &state) {
            if (state == QLatin1String("resuming"))
                return;
            if (state == QLatin1String("authenticated")) {
                if (!std::exchange(asked, true))
                    m_source.requestSync(kSyncEverySec);
                return;
            }
            const bool cantRun = state == QLatin1String("sidecar_missing") || state == QLatin1String("library_not_lockable");
            // A sync that was asked for has its own answer to come, but not from a server that has gone.
            if (asked && m_source.isRunning())
                return;
            end({cantRun                              ? QStringLiteral("failed")
                 : state == QLatin1String("offline")  ? QStringLiteral("offline")
                                                      : QStringLiteral("sign_in"),
                 whyNoSession(state)});
        });
        QObject::connect(&m_source, &chitra::ICloudSource::commandFailed, &loop,
                         [&](const QString &message) { end({QStringLiteral("failed"), message}); });
        QObject::connect(&m_source, &chitra::ICloudSource::syncAccepted, &loop, accepted);
        QObject::connect(&m_source, &chitra::ICloudSource::syncEnded, &loop, [&](const QJsonObject &answer) {
            const QString reason = answer.value(QStringLiteral("reason")).toString();
            if (reason == QLatin1String("recent"))
                accepted();
            end({reason.isEmpty() ? QStringLiteral("synced") : reason, answer.value(QStringLiteral("message")).toString(),
                 answer.value(QStringLiteral("changed")).toInteger(), answer.value(QStringLiteral("deleted")).toInteger()});
        });
        m_source.setDownloadsOnly();
        m_source.start();
        if (timeoutSec > 0)
            QTimer::singleShot(timeoutSec * 1000, &loop, &QEventLoop::quit);
        if (!ended)
            loop.exec();
        QObject::disconnect(&m_source, nullptr, &loop, nullptr);
        return outcome;
    }

private:
    chitra::CatalogDb m_db; // not opened: chitra-sync writes what it finds
    chitra::CacheManager m_cache;
    chitra::ICloudSource m_source; // stops chitra-sync and waits for it as it goes
};

QJsonValue isoTime(std::optional<qint64> epochMs) {
    return epochMs ? QJsonValue(QDateTime::fromSecsSinceEpoch(*epochMs / 1000).toUTC().toString(Qt::ISODate)) : QJsonValue();
}

} // namespace

QJsonObject freshness(const Backend::Options &paths, chitra::query::Catalog &catalog) {
    const std::optional<qint64> synced = catalog.lastSyncMs();
    return {{QStringLiteral("synced_at"), isoTime(synced)}, {QStringLiteral("sync"), startIfDue(paths, synced)}};
}

void noteAge(const QJsonObject &freshness) {
    const QString state = freshness.value(QStringLiteral("sync")).toString();
    if (state == QLatin1String("current"))
        return;
    const QDateTime synced = QDateTime::fromString(freshness.value(QStringLiteral("synced_at")).toString(), Qt::ISODate);
    const QString when = synced.isValid()
        ? QStringLiteral("last synced with iCloud %1").arg(ago(std::max<qint64>(0, synced.secsTo(QDateTime::currentDateTimeUtc()))))
        : QStringLiteral("no sync with iCloud recorded yet");
    note(QStringLiteral("%1; %2").arg(when, state == QLatin1String("started")  ? QStringLiteral("syncing now")
                                            : state == QLatin1String("running") ? QStringLiteral("a sync is running")
                                                                                : explain(state)));
}

void addNotIndexed(QJsonObject *freshness, qint64 photos) {
    freshness->insert(QStringLiteral("not_indexed"), photos);
    if (photos > 0)
        note(QStringLiteral("%1 not looked at for search yet, so recent photos may be missing here")
                 .arg(photos == 1 ? QStringLiteral("1 photo is") : QStringLiteral("%1 photos are").arg(photos)));
}

int runSync(const QStringList &args) {
    const QString command = QStringLiteral("sync");
    QCommandLineParser parser;
    // Not for users. --for-read: a read started this one. --go-on: a `chitra sync` did that stops waiting.
    for (const char *name : {"json", "help", "for-read", "go-on"})
        parser.addOption(QCommandLineOption(QLatin1String(name)));
    parser.addOption(QCommandLineOption(QStringLiteral("timeout"), QString(), QStringLiteral("value")));
    QStringList rest = args;
    rest.removeAt(1);
    if (!parser.parse(rest))
        return usageError(command, parser.errorText());
    if (parser.isSet(QStringLiteral("help"))) {
        out(QStringLiteral(
            "Usage: chitra sync [--timeout <seconds>] [--json]\n"
            "\n"
            "Reads what is new in iCloud and waits until the library here is up to date, whether or not\n"
            "Chitra's window is open. Does nothing within 5 minutes of the last sync.\n"
            "\n"
            "  --timeout    Wait no longer than this; the sync goes on in the background\n"
            "\n"
            "The other commands start a sync like this by themselves when the last one is more than 5\n"
            "minutes ago, and don't wait for it."));
        return 0;
    }
    if (!parser.positionalArguments().isEmpty())
        return usageError(command, QStringLiteral("unexpected argument \"%1\"").arg(parser.positionalArguments().first()));
    int timeoutSec = 0;
    if (parser.isSet(QStringLiteral("timeout"))) {
        bool ok = false;
        timeoutSec = parser.value(QStringLiteral("timeout")).toInt(&ok);
        if (!ok || timeoutSec < 1 || timeoutSec > 86400)
            return usageError(command, QStringLiteral("--timeout is from 1 to 86400 seconds"));
    }

    const Backend::Options paths = Backend::defaultOptions();
    chitra::query::Catalog catalog(paths.dataDir, paths.cacheDir);
    QString error;
    if (!catalog.open(&error)) // also: only a catalog chitra-sync has nothing to migrate in
        return runtimeError(error);

    Outcome outcome;
    if (const QString why = whyNoSync(paths); !why.isEmpty()) {
        outcome.name = why;
    } else if (const std::optional<qint64> last = catalog.lastSyncMs();
               last && isRecent(*last / 1000) && !chitra::syncserver::isRunning(paths.dataDir)) {
        outcome.name = QStringLiteral("recent"); // as chitra-sync would say, but only once it has asked Apple about the session
    } else {
        // Another one that runs keeps it. chitra-sync makes one sync of both, unless nobody waits for this one.
        Fd lock = openLock(paths.dataDir, O_RDWR | O_CREAT);
        const bool mine = chitra::takeLock(lock.fd);
        if (parser.isSet(QStringLiteral("for-read")) && (!mine || !failedLately(lock).isEmpty()))
            return 0;
        if (mine)
            noteAttempt(lock, QStringLiteral("failed")); // until it has come to something: it may be killed
        const bool goesOn = parser.isSet(QStringLiteral("go-on"));
        bool said = false;
        SyncGuest guest(paths);
        outcome = guest.sync(timeoutSec, [&] {
            if (goesOn && !std::exchange(said, true))
                chitra::sayStarted();
        });
        const bool done = outcome.name == QLatin1String("synced") || outcome.name == QLatin1String("recent");
        if (outcome.name == QLatin1String("running")) {
            // Another process waits for it. chitra-sync has to know before this one leaves, or it would end the sync.
            { const Fd closed = std::move(lock); }
            if (chitra::startDetached({QCoreApplication::applicationFilePath(), command, QStringLiteral("--go-on")}, kGoOnMs)
                != chitra::Started::Yes)
                outcome = {QStringLiteral("failed"), QStringLiteral("it took too long and couldn't go on in the background")};
        } else if (mine) {
            noteAttempt(lock, done ? QString() : outcome.name);
        }
    }

    const QString synced = isoTime(catalog.lastSyncMs()).toString();
    const bool upToDate = outcome.name == QLatin1String("synced") || outcome.name == QLatin1String("recent");
    if (parser.isSet(QStringLiteral("json"))) {
        QJsonObject result{{QStringLiteral("outcome"), outcome.name},
                           {QStringLiteral("changed"), outcome.changed},
                           {QStringLiteral("deleted"), outcome.deleted},
                           {QStringLiteral("synced_at"), synced.isEmpty() ? QJsonValue() : QJsonValue(synced)}};
        if (!outcome.message.isEmpty())
            result.insert(QStringLiteral("message"), outcome.message);
        out(QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact)));
    } else if (outcome.name == QLatin1String("synced")) {
        out(outcome.changed + outcome.deleted == 0
                ? QStringLiteral("Up to date: nothing new in iCloud.")
                : QStringLiteral("Up to date: %1 added or changed, %2 deleted.").arg(outcome.changed).arg(outcome.deleted));
    } else if (outcome.name == QLatin1String("recent")) {
        out(QStringLiteral("Up to date: the last sync was less than %1 minutes ago.").arg(kSyncEverySec / 60));
    } else if (outcome.name == QLatin1String("running")) {
        out(QStringLiteral("Still syncing. It goes on in the background; `chitra status` shows how far it is."));
    } else {
        note(QStringLiteral("not synced: %1").arg(outcome.message.isEmpty() ? explain(outcome.name) : outcome.message));
    }
    // With --go-on, "recent" is the sync that was handed over: it ended just before.
    if (outcome.name == QLatin1String("synced") || (parser.isSet(QStringLiteral("go-on")) && outcome.name == QLatin1String("recent")))
        chitra::indexafterclose::startAfterSync(paths);
    return upToDate || outcome.name == QLatin1String("running") ? 0 : 1;
}

} // namespace cli
