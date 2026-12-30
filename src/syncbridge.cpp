#include "syncbridge.h"

#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSocketNotifier>
#include <QUrl>

#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>

#include "cachemanager.h"
#include "catalogdb.h"
#include "syncserver.h"

namespace chitra {

namespace {

CacheTier parseTier(const QString &tierStr) {
    if (tierStr == QLatin1String("preview_source"))
        return CacheTier::PreviewSource;
    if (tierStr == QLatin1String("display"))
        return CacheTier::Display;
    if (tierStr == QLatin1String("original"))
        return CacheTier::Original;
    if (tierStr == QLatin1String("edited"))
        return CacheTier::Edited;
    if (tierStr == QLatin1String("video"))
        return CacheTier::Video;
    return CacheTier::Thumb;
}

// `chitra-sync start` where the library's folder can't hold a server: no locks or no sockets (starter.py).
constexpr int kExitNotLockable = 4;
constexpr int kRounds = 3; // a server of another build, or on its way out, welcomes nobody
constexpr int kStopMs = 1500; // to leave: to connect, send what is left and hear the end

// The complete lines in buffer, after data is added to it.
QList<QByteArray> takeLines(QByteArray &buffer, const QByteArray &data) {
    buffer += data;
    QList<QByteArray> lines;
    qsizetype from = 0;
    for (qsizetype nl; (nl = buffer.indexOf('\n', from)) >= 0; from = nl + 1)
        lines << buffer.mid(from, nl - from);
    buffer.remove(0, from);
    return lines;
}

} // namespace

ICloudSource::ICloudSource(CatalogDb *db, CacheManager *cache,
                           const QString &sessionDir, const QString &syncExecutable,
                           bool icloudWrites, QObject *parent)
    : QObject(parent),
      m_db(db),
      m_cache(cache),
      m_sessionDir(sessionDir),
      m_syncExecutable(syncExecutable),
      m_icloudWrites(icloudWrites) {
    m_assetWriteTimer.setSingleShot(true);
    connect(&m_assetWriteTimer, &QTimer::timeout, this, [this] { finishAssetWrite(); });
    connect(&m_starter, &QProcess::readyReadStandardOutput, this, [this] { starterOutput(false); });
    connect(&m_starter, &QProcess::readyReadStandardError, this, [this] { starterOutput(true); });
    connect(&m_starter, &QProcess::finished, this, &ICloudSource::onStarterFinished);
    // Never from inside start(): whoever started this hears how it went once start() has returned.
    connect(&m_starter, &QProcess::errorOccurred, this, &ICloudSource::onStarterError, Qt::QueuedConnection);
}

ICloudSource::~ICloudSource() {
    stop();
}

void ICloudSource::setDownloadsOnly() {
    m_downloadsOnly = true;
    m_syncPaused = true; // no sync once signed in
}

void ICloudSource::start(bool autoResume) {
    if (m_link != Link::Off)
        return;
    if (m_syncExecutable.isEmpty() || !m_db || !m_cache) {
        m_authState = m_syncExecutable.isEmpty() ? QStringLiteral("sidecar_missing") : QStringLiteral("offline");
        clearAuthHint();
        emit authRequired(m_authState, m_authHint);
        return;
    }

    m_stopping = false;
    m_videoStreaming = false;
    m_assetLinks = false;
    m_uploadPosts = false;
    m_schemaErrorReported = false;
    m_alreadyOpen = false;
    m_endedUnexpectedly = false;
    setCapabilities({});
    m_rounds = 0;
    m_link = Link::Greeting; // what is sent until connectToServer() waits for the welcome
    sendCommand(QStringLiteral("hello"), {
        {QStringLiteral("protocol"), kSyncProtocolVersion},
        {QStringLiteral("icloud_writes"), m_icloudWrites},
        {QStringLiteral("sync_paused"), m_syncPaused},
        {QStringLiteral("work_after_close"), m_workAfterClose},
        {QStringLiteral("record"), m_record},
    });
    if (autoResume) {
        m_authState = QStringLiteral("resuming");
        clearAuthHint();
        emit authRequired(m_authState, m_authHint);
        sendCommand(QStringLiteral("auth_resume"),
                    m_appleId.isEmpty() ? QJsonObject{} : QJsonObject{{QStringLiteral("apple_id"), m_appleId}});
    }
    connectToServer();
}

void ICloudSource::connectToServer() {
    ++m_rounds;
    m_received.clear();
    // Immediate: it fails at once where nobody listens, or the server has too many waiting.
    m_socket = syncserver::connect(QFileInfo(m_db->dbPath()).absolutePath(), nullptr, true);
    if (m_socket.fd >= 0) {
        // The server compares the canonical paths, and makes them so.
        const QByteArray first = QJsonDocument(QJsonObject{
            {QStringLiteral("role"), m_downloadsOnly ? QStringLiteral("guest") : QStringLiteral("app")},
            {QStringLiteral("db"), QFileInfo(m_db->dbPath()).absoluteFilePath()},
            {QStringLiteral("cache_dir"), QFileInfo(m_cache->cacheRoot()).absoluteFilePath()},
            {QStringLiteral("session_dir"), QFileInfo(m_sessionDir).absoluteFilePath()},
        }).toJson(QJsonDocument::Compact) + '\n';
        // A new connection's buffer is empty: one short line goes whole, or not at all.
        if (::send(m_socket.fd, first.constData(), size_t(first.size()), MSG_NOSIGNAL) == first.size()) {
            m_link = Link::Greeting;
            m_reader = std::make_unique<QSocketNotifier>(m_socket.fd, QSocketNotifier::Read);
            connect(m_reader.get(), &QSocketNotifier::activated, this, &ICloudSource::onReadable);
            return;
        }
        m_socket = Fd();
    }
    startServer();
}

void ICloudSource::startServer() {
    if (m_startsNoServer) {
        ended(1);
        return;
    }
    if (m_rounds > kRounds) {
        emit debugLogLine(QStringLiteral("The chitra-sync server ended as soon as it started"));
        ended(1);
        return;
    }
    m_link = Link::Starting;
    m_starterOut[0].clear();
    m_starterOut[1].clear();
    m_starter.setProcessEnvironment(syncserver::environment());
    m_starter.start(m_syncExecutable, {
        QStringLiteral("start"),
        QStringLiteral("--db"), m_db->dbPath(),
        QStringLiteral("--cache-dir"), m_cache->cacheRoot(),
        QStringLiteral("--session-dir"), m_sessionDir,
    });
}

void ICloudSource::onReadable() {
    const quint64 generation = m_linkGeneration;
    QByteArray data;
    bool end = false;
    for (char part[65536];;) {
        const ssize_t n = ::recv(m_socket.fd, part, sizeof part, 0);
        if (n > 0) {
            data.append(part, n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        end = n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK);
        break;
    }
    for (const QByteArray &line : takeLines(m_received, data)) {
        if (m_link == Link::Greeting) {
            if (line != "welcome") {
                end = true;
                break;
            }
            m_link = Link::Open;
            writeUnsent();
        } else if (line.startsWith('#')) {
            if (const QByteArray text = line.mid(1).trimmed(); !text.isEmpty())
                emit debugLogLine(QString::fromUtf8(text));
        } else if (line.startsWith('=')) { // the end, and how it went
            ended(line.mid(1).toInt());
            return;
        } else if (QJsonParseError error; true) {
            const QJsonDocument doc = QJsonDocument::fromJson(line, &error);
            if (error.error == QJsonParseError::NoError && doc.isObject())
                handleMessage(doc.object());
        }
        if (generation != m_linkGeneration || m_link == Link::Off)
            return; // what it set off ended this connection
    }
    if (!end)
        return;
    if (m_link != Link::Greeting) {
        ended(m_stopping ? 0 : 1); // without its end: the server crashed
    } else { // a server on its way out, or of another build: the commands wait for the next one
        QByteArray unsent = std::exchange(m_unsent, {});
        closeLink();
        m_unsent = std::move(unsent);
        startServer();
    }
}

void ICloudSource::writeUnsent() {
    while (!m_unsent.isEmpty()) {
        const ssize_t n = ::send(m_socket.fd, m_unsent.constData(), size_t(m_unsent.size()), MSG_NOSIGNAL);
        if (n > 0) {
            m_unsent.remove(0, n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!m_writer) {
                m_writer = std::make_unique<QSocketNotifier>(m_socket.fd, QSocketNotifier::Write);
                connect(m_writer.get(), &QSocketNotifier::activated, this, &ICloudSource::writeUnsent);
            }
            m_writer->setEnabled(true);
            return;
        } else {
            m_unsent.clear(); // the server is gone, which the reader hears
        }
    }
    if (m_writer)
        m_writer->setEnabled(false);
}

void ICloudSource::starterOutput(bool stdErr) {
    const QByteArray data = stdErr ? m_starter.readAllStandardError() : m_starter.readAllStandardOutput();
    for (const QByteArray &raw : takeLines(m_starterOut[stdErr], data)) {
        const QByteArray line = raw.trimmed();
        if (!stdErr && line.startsWith('{')) { // why the server couldn't start, said as to a client
            if (const QJsonDocument doc = QJsonDocument::fromJson(line); doc.isObject())
                handleMessage(doc.object());
        } else if (!line.isEmpty()) {
            emit debugLogLine(QString::fromUtf8(line));
        }
    }
}

void ICloudSource::onStarterFinished(int exitCode, QProcess::ExitStatus exitStatus) {
    for (const bool stdErr : {false, true}) {
        starterOutput(stdErr);
        m_starterOut[stdErr] += '\n'; // what it said last, without a newline
        starterOutput(stdErr);
    }
    if (m_link != Link::Starting)
        return;
    if (exitStatus == QProcess::NormalExit && exitCode == 0) // a server listens now
        connectToServer();
    else
        ended(exitStatus == QProcess::NormalExit ? exitCode : 1);
}

void ICloudSource::onStarterError(QProcess::ProcessError error) {
    if (error != QProcess::FailedToStart || m_link != Link::Starting)
        return; // else it finished, and said so
    closeLink();
    finishAssetWrite();
    setCapabilities({});
    if (m_stopping)
        return;
    m_authState = QStringLiteral("sidecar_missing");
    clearAuthHint();
    emit authRequired(m_authState, m_authHint);
    emit syncProgress(sourceId(), 0, 0, QStringLiteral("idle"));
    emit backgroundProgress({}, 0, 0);
    emit workStopped();
    emit debugLogLine(QStringLiteral("chitra-sync (%1): %2").arg(m_starter.program(), m_starter.errorString()));
    emit errorOccurred(tr("Part of Chitra is missing, so it can’t sync. Reinstall Chitra."));
}

void ICloudSource::closeLink() {
    m_reader.reset();
    m_writer.reset();
    m_socket = Fd();
    m_link = Link::Off;
    m_unsent.clear();
    m_received.clear();
    ++m_linkGeneration;
}

bool ICloudSource::startAssetWrite(bool deletion, const QStringList &assetIds, QJsonObject args) {
    if (!m_icloudWrites || !(deletion ? m_capabilities.remove : m_capabilities.favorite) || !isRunning()
        || m_assetWrite || assetIds.isEmpty() || assetIds.size() > kMaxAssetWrite)
        return false;
    m_assetWrite = m_nextId;
    m_assetWriteDeletes = deletion;
    m_assetWriteIds = assetIds;
    args.insert(QStringLiteral("source_id"), QStringLiteral("icloud"));
    args.insert(QStringLiteral("asset_ids"), QJsonArray::fromStringList(assetIds));
    sendCommand(deletion ? QStringLiteral("delete_asset") : QStringLiteral("set_favorite"), args);
    // The sidecar sends 100 photos at a time, each library's by themselves: one request more
    // when the photos are from both.
    m_assetWriteTimer.start(45000 * (int((assetIds.size() + 99) / 100) + 1));
    return true;
}

bool ICloudSource::setFavorite(const QStringList &assetIds, bool favorite) {
    return startAssetWrite(false, assetIds, {{QStringLiteral("favorite"), favorite}});
}

bool ICloudSource::deleteAssets(const QStringList &assetIds) {
    return startAssetWrite(true, assetIds);
}

void ICloudSource::finishAssetWrite(const QStringList &done) {
    if (!m_assetWrite)
        return;
    m_assetWrite = 0;
    m_assetWriteIds.clear();
    m_assetWriteTimer.stop();
    if (m_assetWriteDeletes)
        emit deleteFinished(done);
    else
        emit favoriteFinished(done);
}

int ICloudSource::upload(const QJsonArray &files, bool hold, const QString &albumId, bool post) {
    if (!m_icloudWrites || !m_capabilities.upload || !isRunning() || files.isEmpty()
        || (!albumId.isEmpty() && !(post ? m_capabilities.sharedAlbums && m_uploadPosts : m_capabilities.albums)))
        return 0;
    const int id = m_nextId;
    QJsonObject args{{QStringLiteral("files"), files}, {QStringLiteral("hold"), hold}};
    if (!albumId.isEmpty())
        args.insert(post ? QStringLiteral("post_album_id") : QStringLiteral("album_id"), albumId);
    sendCommand(QStringLiteral("upload"), args);
    return id;
}

int ICloudSource::createAlbum(const QString &title) {
    if (!m_icloudWrites || !m_capabilities.albums || !isRunning() || title.trimmed().isEmpty())
        return 0;
    const int id = m_nextId;
    sendCommand(QStringLiteral("album_create"), {{QStringLiteral("title"), title}});
    return id;
}

int ICloudSource::addToAlbum(const QString &albumId, const QStringList &assetIds) {
    if (!m_icloudWrites || !m_capabilities.albums || !isRunning() || albumId.isEmpty() || assetIds.isEmpty())
        return 0;
    const int id = m_nextId;
    sendCommand(QStringLiteral("album_add"), {{QStringLiteral("album_id"), albumId},
                                              {QStringLiteral("asset_ids"), QJsonArray::fromStringList(assetIds)}});
    return id;
}

int ICloudSource::deleteAlbum(const QString &albumId) {
    if (!m_icloudWrites || !m_capabilities.albums || !isRunning() || albumId.isEmpty())
        return 0;
    const int id = m_nextId;
    sendCommand(QStringLiteral("album_delete"), {{QStringLiteral("album_id"), albumId}});
    return id;
}

int ICloudSource::postToSharedAlbum(const QString &albumId, const QStringList &assetIds) {
    if (!m_icloudWrites || !m_capabilities.sharedAlbums || !isRunning() || albumId.isEmpty() || assetIds.isEmpty())
        return 0;
    const int id = m_nextId;
    sendCommand(QStringLiteral("shared_album_add"), {{QStringLiteral("album_id"), albumId},
                                                     {QStringLiteral("asset_ids"), QJsonArray::fromStringList(assetIds)}});
    return id;
}

void ICloudSource::cancelSharedAlbumPost(int requestId) {
    sendCommand(QStringLiteral("shared_album_cancel"), {{QStringLiteral("id"), requestId}});
}

int ICloudSource::sendAlbumRemoval(bool shared, const QString &albumId, const QStringList &assetIds) {
    if (!m_icloudWrites || !(shared ? m_capabilities.sharedAlbums : m_capabilities.albums) || !isRunning()
        || albumId.isEmpty() || assetIds.isEmpty() || assetIds.size() > kMaxAssetWrite)
        return 0;
    const int id = m_nextId;
    sendCommand(shared ? QStringLiteral("shared_album_remove") : QStringLiteral("album_remove"),
                {{QStringLiteral("album_id"), albumId},
                 {QStringLiteral("asset_ids"), QJsonArray::fromStringList(assetIds)}});
    return id;
}

int ICloudSource::removeFromAlbum(const QString &albumId, const QStringList &assetIds) {
    return sendAlbumRemoval(false, albumId, assetIds);
}

int ICloudSource::removeFromSharedAlbum(const QString &albumId, const QStringList &assetIds) {
    return sendAlbumRemoval(true, albumId, assetIds);
}

void ICloudSource::cancelWaitingAlbumAdds() {
    sendCommand(QStringLiteral("album_waiting_cancel"));
}

void ICloudSource::sendUploadIds(const QString &cmd, const QList<qint64> &uploadIds) {
    if (uploadIds.isEmpty() || !isRunning())
        return;
    QJsonArray ids;
    for (qint64 id : uploadIds)
        ids.append(id);
    sendCommand(cmd, {{QStringLiteral("upload_ids"), ids}});
}

void ICloudSource::releaseUploads(const QList<qint64> &uploadIds) {
    sendUploadIds(QStringLiteral("upload_release"), uploadIds);
}

void ICloudSource::retryUploads(const QList<qint64> &uploadIds) {
    sendUploadIds(QStringLiteral("upload_retry"), uploadIds);
}

void ICloudSource::discardUploads(const QList<qint64> &uploadIds) {
    sendUploadIds(QStringLiteral("upload_discard"), uploadIds);
}

bool ICloudSource::requestVideoStream(const QString &assetId) {
    if (!m_videoStreaming || !isRunning())
        return false;
    sendCommand(QStringLiteral("open_video"), {
        {QStringLiteral("asset_id"), assetId},
        {QStringLiteral("request_id"), ++m_videoStreamRequest},
    });
    return true;
}

void ICloudSource::cancelVideoStream() {
    ++m_videoStreamRequest;
    if (m_videoStreaming && isRunning())
        sendCommand(QStringLiteral("close_video"));
}

void ICloudSource::requestSync(int unlessWithinSec) {
    sendCommand(QStringLiteral("sync_start"), {{QStringLiteral("unless_within"), unlessWithinSec},
                                               {QStringLiteral("work_after_close"), m_workAfterClose}});
}

int ICloudSource::requestLink(const QString &assetId) {
    if (!m_assetLinks || !isRunning())
        return 0;
    const int id = m_nextId;
    sendCommand(QStringLiteral("asset_link"),
                {{QStringLiteral("asset_id"), assetId}, {QStringLiteral("request_id"), id}});
    return id;
}

void ICloudSource::stop() {
    if (m_link == Link::Off)
        return;
    m_stopping = true;
    const QDeadlineTimer deadline(kStopMs);
    // Connect first, within the same time: what was sent meanwhile (a sign_out) still goes out.
    while (!deadline.hasExpired()) {
        if (m_link == Link::Starting) {
            if (!m_starter.waitForFinished(int(deadline.remainingTime())))
                break; // its finished signal connected, or ended the link
        } else if (m_link == Link::Greeting) {
            if (!ready(m_socket.fd, int(deadline.remainingTime())))
                break;
            onReadable();
        } else {
            break;
        }
    }
    if (m_link == Link::Starting) {
        m_starter.kill(); // a server it started goes on, and ends when nobody comes
        m_starter.waitForFinished(1000);
    } else if (m_link == Link::Open) {
        const Fd connection(::fcntl(m_socket.fd, F_DUPFD_CLOEXEC, 0)); // open after the end, which closes m_socket
        sendCommand(QStringLiteral("shutdown"));
        while (!m_unsent.isEmpty() && m_link == Link::Open) {
            pollfd p{m_socket.fd, POLLOUT, 0};
            if (::poll(&p, 1, int(deadline.remainingTime())) <= 0)
                break;
            writeUnsent();
        }
        ::shutdown(m_socket.fd, SHUT_WR);
        // Its answers to the last commands, and the end.
        while (m_link == Link::Open && ready(m_socket.fd, int(deadline.remainingTime())))
            onReadable();
        // The server closes the connection after the end: at once, or for its last client by exiting.
        // So a command doesn't end before the server it leaves alone (#771).
        for (char rest[64]; connection.fd >= 0 && ready(connection.fd, int(deadline.remainingTime()))
                            && ::recv(connection.fd, rest, sizeof rest, 0) > 0;) {
        }
    }
    if (m_link != Link::Off)
        ended(0);
}

void ICloudSource::resumeAuth(const QString &appleId) {
    if (!appleId.isEmpty())
        m_appleId = appleId.trimmed().toLower();
    if (!isRunning()) {
        start(true);
        return;
    }
    m_authState = QStringLiteral("resuming");
    clearAuthHint();
    emit authRequired(m_authState, m_authHint);
    sendCommand(QStringLiteral("auth_resume"),
                m_appleId.isEmpty() ? QJsonObject{} : QJsonObject{{QStringLiteral("apple_id"), m_appleId}});
}

void ICloudSource::signIn(const QString &appleId, const QString &password) {
    m_appleId = appleId.trimmed().toLower();
    // Do NOT send auth_resume when starting for an explicit login, or its response
    // can race with auth_login and clobber needs_2fa.
    if (!isRunning())
        start(false);
    if (!isRunning())
        return;
    m_authState = QStringLiteral("signing_in");
    clearAuthHint();
    emit authRequired(m_authState, m_authHint);
    sendCommand(QStringLiteral("auth_login"), {
        {QStringLiteral("apple_id"), m_appleId},
        {QStringLiteral("password"), password},
    });
}

void ICloudSource::submit2FA(const QString &code) {
    if (!isRunning())
        return;
    m_authState = QStringLiteral("verifying_2fa");
    clearAuthHint();
    emit authRequired(m_authState, m_authHint);
    sendCommand(QStringLiteral("auth_2fa"), {
        {QStringLiteral("code"), code.trimmed()},
    });
}

void ICloudSource::signOut(bool removeLibrary) {
    // A stopped sidecar left its session on disk: only a running one deletes it.
    start(false);
    // It may still be starting; what it is sent waits for it.
    if (m_link == Link::Off) { // nothing can be deleted, so don't say it was
        if (m_syncExecutable.isEmpty())
            emit errorOccurred(tr("Part of Chitra is missing, so it can’t sync. Reinstall Chitra."));
        return;
    }
    sendCommand(QStringLiteral("sign_out"),
                removeLibrary ? QJsonObject{{QStringLiteral("remove_library"), true}} : QJsonObject{});
    m_appleId.clear();
    clearAuthHint();
    m_authState = removeLibrary ? QStringLiteral("clearing_library") : QStringLiteral("needs_login");
    emit authRequired(m_authState, m_authHint);
    // The sidecar drops everything it was asked for.
    emit workStopped();
}

void ICloudSource::clearLibrary() {
    if (!isRunning())
        return;
    sendCommand(QStringLiteral("clear_library"));
    if (m_authState == QLatin1String("account_mismatch")) { // the only time it does anything
        m_authState = QStringLiteral("clearing_library");
        emit authRequired(m_authState, m_authHint);
    }
    emit workStopped();
}

void ICloudSource::applyDeletions(int revision) {
    sendCommand(QStringLiteral("deletions_apply"), {{QStringLiteral("revision"), revision}});
}

void ICloudSource::setSyncPaused(bool paused) {
    if (m_syncPaused == paused)
        return;
    m_syncPaused = paused;
    if (!isRunning())
        return;
    if (paused)
        sendCommand(QStringLiteral("sync_stop"));
    else if (m_authState == QLatin1String("authenticated"))
        refresh();
}

void ICloudSource::setWorkAfterClose(bool on) {
    if (m_workAfterClose == on)
        return;
    m_workAfterClose = on;
    if (isRunning())
        sendCommand(QStringLiteral("work_after_close"), {{QStringLiteral("on"), on}});
}

void ICloudSource::refresh(bool fromFocus) {
    if (!isRunning()) {
        start(true);
        return;
    }
    if (m_authState == QLatin1String("offline")) { // running, but it couldn't reach iCloud
        resumeAuth(m_appleId);
        return;
    }
    if (m_syncPaused) {
        // Only open the libraries canAlbums waits for, if a failed discovery left them closed.
        if (m_authState == QLatin1String("authenticated") && m_icloudWrites && !m_capabilities.albums)
            sendCommand(QStringLiteral("libraries_open"));
        return;
    }
    QJsonObject args{{QStringLiteral("mode"), QStringLiteral("incremental")}};
    if (fromFocus)
        args.insert(QStringLiteral("trigger"), QStringLiteral("focus"));
    sendCommand(QStringLiteral("sync_start"), args);
}

void ICloudSource::requestAsset(const QString &assetId, CacheTier tier, bool highPriority) {
    if (!assetId.isEmpty())
        requestAssets({assetId}, tier, highPriority);
}

void ICloudSource::requestAssets(const QStringList &assetIds, CacheTier tier, bool highPriority) {
    // Backend::requestAssetFromSource ends requests that can't arrive, under each asset's own
    // source; this side can't tell a Shared Album photo from a library one.
    if (assetIds.isEmpty() || !isRunning())
        return;
    QJsonArray ids;
    for (const QString &id : assetIds) {
        if (!id.isEmpty())
            ids.append(id);
    }
    if (ids.isEmpty())
        return;
    sendCommand(QStringLiteral("fetch_assets"), {
        {QStringLiteral("tier"), cacheTierName(tier)},
        {QStringLiteral("asset_ids"), ids},
        {QStringLiteral("priority"), highPriority ? QStringLiteral("high") : QStringLiteral("normal")},
    });
}

void ICloudSource::requestForExport(const QString &assetId, CacheTier tier, bool makeWay) {
    QJsonObject fields{
        {QStringLiteral("tier"), cacheTierName(tier)},
        {QStringLiteral("asset_ids"), QJsonArray{assetId}},
        {QStringLiteral("priority"), QStringLiteral("export")},
    };
    if (makeWay)
        fields.insert(QStringLiteral("make_way"), true);
    sendCommand(QStringLiteral("fetch_assets"), fields);
}

void ICloudSource::cancelAssetRequests(const QStringList &assetIds, CacheTier tier) {
    emit assetRequestsCancelled(assetIds, tier);
    if (m_link == Link::Off || assetIds.isEmpty())
        return;
    QJsonArray ids;
    for (const QString &id : assetIds)
        ids.append(id);
    sendCommand(QStringLiteral("cancel_fetches"), {
        {QStringLiteral("tier"), cacheTierName(tier)},
        {QStringLiteral("asset_ids"), ids},
    });
}

void ICloudSource::sendCommand(const QString &cmd, const QJsonObject &extra) {
    if (m_link == Link::Off)
        return;
    QJsonObject payload = extra;
    if (!payload.contains(QStringLiteral("id"))) // shared_album_cancel names the command it stops
        payload.insert(QStringLiteral("id"), m_nextId++);
    payload.insert(QStringLiteral("cmd"), cmd);
    m_unsent += QJsonDocument(payload).toJson(QJsonDocument::Compact) + '\n';
    if (m_link == Link::Open && !(m_writer && m_writer->isEnabled()))
        writeUnsent();
}

void ICloudSource::ended(int status) {
    closeLink();
    finishAssetWrite();
    // A sidecar that isn't there can't perform any write.
    setCapabilities({});
    emit deletionsHeld(0, 0, false); // nor apply deletions; the next one says what it holds
    emit albumWaiting(0, {}); // nor cancel the photos waiting for albums; the next one's hello says them again

    if (m_stopping)
        return;
    m_endedUnexpectedly = true; // the session is as it was: nothing to sign in to
    // `already_open` is the app's own state, as `library_not_lockable` is: neither is retried on focus.
    m_authState = status == kExitNotLockable ? QStringLiteral("library_not_lockable")
        : m_alreadyOpen ? QStringLiteral("already_open") : QStringLiteral("offline");
    clearAuthHint();
    emit authRequired(m_authState, m_authHint);
    emit syncProgress(sourceId(), 0, 0, QStringLiteral("idle"));
    emit backgroundProgress({}, 0, 0);
    emit workStopped();
    if (status != 0)
        emit debugLogLine(QStringLiteral("chitra-sync exited with code %1").arg(status));
    // An error event already explains why the server turned this app away or quit, and the state why it
    // can't run here.
    if (status != 0 && status != kExitNotLockable && !m_schemaErrorReported && !m_alreadyOpen)
        emit errorOccurred(tr("Sync stopped unexpectedly. Your photos on this computer are safe."));
}

void ICloudSource::setCapabilities(const SyncCapabilities &caps) {
    if (caps == m_capabilities)
        return;
    m_capabilities = caps;
    emit capabilitiesChanged();
}

// The photos an answer names as failed: asset id -> code.
static QMap<QString, QString> failures(const QJsonObject &answer) {
    QMap<QString, QString> failed;
    for (const QJsonValue &value : answer.value(QStringLiteral("failed")).toArray())
        failed.insert(value.toObject().value(QStringLiteral("asset_id")).toString(),
                      value.toObject().value(QStringLiteral("code")).toString());
    return failed;
}

void ICloudSource::handleMessage(const QJsonObject &obj) {
    const QString event = obj.value(QStringLiteral("event")).toString();
    if (event == QLatin1String("hello")) {
        m_videoStreaming = obj.value(QStringLiteral("video_streaming")).toBool(false);
        m_assetLinks = obj.value(QStringLiteral("asset_links")).toBool(false);
        const bool uploadPosts = obj.value(QStringLiteral("upload_posts")).toBool(false);
        if (std::exchange(m_uploadPosts, uploadPosts) != uploadPosts)
            emit capabilitiesChanged(); // which Shared Albums take dropped files
        return;
    }

    if (event == QLatin1String("capabilities")) {
        // Only an explicit true enables a write; a missing or malformed flag keeps it off.
        const auto flag = [&obj](const char *key) {
            return obj.value(QLatin1String(key)).toBool(false);
        };
        setCapabilities({flag("canFavorite"), flag("canHide"), flag("canDelete"),
                         flag("canUpload"), flag("canAlbums"), flag("canSharedAlbums")});
        return;
    }

    if (event == QLatin1String("libraries_failed")) {
        m_librariesOpening = false;
        emit capabilitiesChanged();
        return;
    }

    if (event == QLatin1String("favorite_result") || event == QLatin1String("delete_result")) {
        if (!m_assetWrite || obj.value(QStringLiteral("id")).toInt(-1) != m_assetWrite
            || m_assetWriteDeletes != (event == QLatin1String("delete_result")))
            return;
        QStringList done;
        for (const QJsonValue &id : obj.value(QStringLiteral("done")).toArray()) {
            if (m_assetWriteIds.contains(id.toString()))
                done << id.toString();
        }
        finishAssetWrite(done);
        return;
    }

    if (event == QLatin1String("album_created")) {
        emit albumCreated(obj.value(QStringLiteral("id")).toInt(), obj.value(QStringLiteral("ok")).toBool(false),
                          obj.value(QStringLiteral("album_id")).toString(), obj.value(QStringLiteral("code")).toString());
        return;
    }

    const bool fromUpload = obj.value(QStringLiteral("from_upload")).toBool(false); // v30
    if (event == QLatin1String("shared_album_progress") && fromUpload) {
        // One sent before the sign-out was read: no answer may follow to end the posting it would show.
        if (m_authState != QLatin1String("authenticated"))
            return;
        emit uploadPostProgress(obj.value(QStringLiteral("album_id")).toString(), obj.value(QStringLiteral("done")).toInt(),
                                obj.value(QStringLiteral("total")).toInt());
        return;
    }
    if (event == QLatin1String("shared_album_progress")) {
        emit sharedAlbumProgress(obj.value(QStringLiteral("id")).toInt(), obj.value(QStringLiteral("done")).toInt(),
                                 obj.value(QStringLiteral("total")).toInt());
        return;
    }

    if (event == QLatin1String("album_added") || event == QLatin1String("shared_album_added")) {
        QStringList added, waiting;
        for (const QJsonValue &id : obj.value(QStringLiteral("added")).toArray())
            added << id.toString();
        for (const QJsonValue &id : obj.value(QStringLiteral("waiting")).toArray())
            waiting << id.toString();
        if (fromUpload && event == QLatin1String("shared_album_added")) {
            QMap<QString, QString> names; // the files the user dropped, which the line about them names
            for (const QJsonValue &value : obj.value(QStringLiteral("failed")).toArray()) {
                const QString name = value.toObject().value(QStringLiteral("filename")).toString();
                if (!name.isEmpty())
                    names.insert(value.toObject().value(QStringLiteral("asset_id")).toString(), name);
            }
            emit uploadPostFinished(obj.value(QStringLiteral("album_id")).toString(), added, waiting, failures(obj),
                                    names, obj.value(QStringLiteral("code")).toString(),
                                    obj.value(QStringLiteral("last")).toBool(false));
        } else {
            emit albumAdded(obj.value(QStringLiteral("id")).toInt(), added, waiting, failures(obj),
                            obj.value(QStringLiteral("code")).toString());
        }
        return;
    }

    if (event == QLatin1String("album_removed") || event == QLatin1String("shared_album_removed")) {
        QStringList removed;
        for (const QJsonValue &id : obj.value(QStringLiteral("removed")).toArray())
            removed << id.toString();
        emit albumRemoved(obj.value(QStringLiteral("id")).toInt(), removed, failures(obj),
                          obj.value(QStringLiteral("code")).toString());
        return;
    }

    if (event == QLatin1String("album_waiting")) {
        QStringList albums;
        for (const QJsonValue &album : obj.value(QStringLiteral("albums")).toArray())
            albums << album.toObject().value(QStringLiteral("album_id")).toString();
        emit albumWaiting(qMax(0, obj.value(QStringLiteral("count")).toInt()), albums);
        return;
    }

    if (event == QLatin1String("album_deleted")) {
        emit albumDeleted(obj.value(QStringLiteral("id")).toInt(), obj.value(QStringLiteral("album_id")).toString(),
                          obj.value(QStringLiteral("ok")).toBool(false), obj.value(QStringLiteral("code")).toString());
        return;
    }

    if (event == QLatin1String("upload_queued")) {
        QList<qint64> ids;
        for (const QJsonValue &u : obj.value(QStringLiteral("uploads")).toArray())
            ids.push_back(u.toObject().value(QStringLiteral("upload_id")).toInteger());
        emit uploadQueued(obj.value(QStringLiteral("id")).toInt(), obj.value(QStringLiteral("ok")).toBool(false),
                          obj.value(QStringLiteral("code")).toString(), ids);
        return;
    }

    if (event == QLatin1String("upload_state")) {
        const qint64 id = obj.value(QStringLiteral("upload_id")).toInteger();
        if (id <= 0)
            return;
        const QString state = obj.value(QStringLiteral("state")).toString();
        const QString assetId = obj.value(QStringLiteral("asset_id")).toString();
        if (!assetId.isEmpty() && (state == QLatin1String("done") || state == QLatin1String("duplicate")))
            emit uploadReplaced(id, assetId);
        emit uploadStateChanged(id, state, obj.value(QStringLiteral("code")).toString(),
                                obj.value(QStringLiteral("path")).toString());
        return;
    }

    if (event == QLatin1String("auth_state")) {
        m_authState = obj.value(QStringLiteral("state")).toString(QStringLiteral("offline"));
        m_authHintCode = obj.value(QStringLiteral("hint_code")).toString();
        m_authHintFallback = obj.value(QStringLiteral("hint")).toString();
        m_authHint = localizedAuthHint(m_authHintCode, m_authHintFallback);
        if (const QString aid = obj.value(QStringLiteral("apple_id")).toString(); !aid.isEmpty())
            m_appleId = aid;
        else if (m_authState == QLatin1String("needs_login"))
            m_appleId.clear();
        if (m_authState != QLatin1String("authenticated"))
            finishAssetWrite();
        m_librariesOpening = m_authState == QLatin1String("authenticated");
        emit authRequired(m_authState, m_authHint);
        // Paused, the sidecar opens the libraries after signing in by itself.
        if (m_authState == QLatin1String("authenticated") && !m_syncPaused)
            refresh();
        return;
    }

    if (event == QLatin1String("sync_outcome")) {
        emit syncOutcome(obj.value(QStringLiteral("ok")).toBool(false));
        return;
    }

    if (event == QLatin1String("sync_ended")) {
        emit syncEnded(obj);
        return;
    }

    if (event == QLatin1String("sync_progress")) {
        const int synced = obj.value(QStringLiteral("synced")).toInt();
        const int total = obj.value(QStringLiteral("total")).toInt();
        const QString phase = obj.value(QStringLiteral("phase")).toString();
        emit syncProgress(sourceId(), synced, total, phase);
        return;
    }

    if (event == QLatin1String("background_progress")) {
        emit backgroundProgress(obj.value(QStringLiteral("phase")).toString(), obj.value(QStringLiteral("done")).toInt(),
                                obj.value(QStringLiteral("total")).toInt());
        return;
    }

    if (event == QLatin1String("catalog_batch")) {
        emit catalogChanged(obj.value(QStringLiteral("deleted")).toInt() > 0, obj.value(QStringLiteral("updated")).toInt() > 0);
        return;
    }

    if (event == QLatin1String("library_cleared")) {
        emit libraryCleared();
        return;
    }

    if (event == QLatin1String("library_removal")) {
        emit libraryRemovalProgress(qBound(0, obj.value(QStringLiteral("percent")).toInt(), 100));
        return;
    }

    if (event == QLatin1String("deletions_held")) {
        emit deletionsHeld(qMax(0, obj.value(QStringLiteral("count")).toInt()),
                           obj.value(QStringLiteral("revision")).toInt(),
                           obj.value(QStringLiteral("notify")).toBool(false));
        return;
    }

    if (event == QLatin1String("albums_updated")) {
        emit albumsChanged();
        return;
    }

    if (event == QLatin1String("video_stream_ready") || event == QLatin1String("video_stream_failed")) {
        if (obj.value(QStringLiteral("request_id")).toInt(-1) != m_videoStreamRequest)
            return;
        QString url;
        if (event == QLatin1String("video_stream_ready")) {
            const QUrl candidate(obj.value(QStringLiteral("url")).toString());
            if (candidate.scheme() == QLatin1String("http") && candidate.host() == QLatin1String("127.0.0.1")
                && candidate.port() > 0 && candidate.userInfo().isEmpty() && !candidate.path().isEmpty())
                url = candidate.toString();
        }
        emit videoStreamReady(obj.value(QStringLiteral("source_id")).toString(sourceId()),
                              obj.value(QStringLiteral("asset_id")).toString(), url);
        return;
    }

    if (event == QLatin1String("asset_link")) {
        QJsonObject link;
        if (obj.value(QStringLiteral("url")).toString().isEmpty()) {
            link.insert(QStringLiteral("error"), obj.value(QStringLiteral("error")).toString(QStringLiteral("no link")));
        } else {
            for (const QString &key : {QStringLiteral("url"), QStringLiteral("size"), QStringLiteral("expires")}) {
                if (obj.contains(key))
                    link.insert(key, obj.value(key));
            }
        }
        emit assetLink(obj.value(QStringLiteral("request_id")).toInt(), link);
        return;
    }

    if (event == QLatin1String("asset_ready")) {
        const QString evSourceId = obj.value(QStringLiteral("source_id")).toString(sourceId());
        const QString assetId = obj.value(QStringLiteral("asset_id")).toString();
        const CacheTier tier = parseTier(obj.value(QStringLiteral("tier")).toString());
        const QString relPath = obj.value(QStringLiteral("rel_path")).toString();
        const QString cacheKey = obj.value(QStringLiteral("cache_key")).toString(
            evSourceId + QLatin1Char('|') + assetId);

        QString absPath;
        if (m_cache && !relPath.isEmpty()) {
            const QString rootCanon = QDir(m_cache->cacheRoot()).canonicalPath();
            const QString candidate = QDir(m_cache->cacheRoot()).filePath(relPath);
            const QFileInfo fi(candidate);
            const QString fileCanon = fi.canonicalFilePath();
            if (fi.isFile() && !rootCanon.isEmpty() && fileCanon.startsWith(rootCanon + QLatin1Char('/'))) {
                // Keep asset_ready handling lightweight on the GUI thread: chitra-sync already
                // writes cache_entries in SQLite WAL, so avoid redundant writes/evictions unless missing.
                if (m_cache->lookupPath(cacheKey, tier, false).isEmpty())
                    absPath = m_cache->registerExistingFile(cacheKey, tier, relPath);
                else
                    absPath = candidate;
            }
        }
        if (!absPath.isEmpty())
            emit assetReady(evSourceId, assetId, tier, absPath);
        else
            emit assetFailed(evSourceId, assetId, tier, QStringLiteral("Cached file missing"));
        return;
    }

    if (event == QLatin1String("asset_progress")) {
        const QString evSourceId = obj.value(QStringLiteral("source_id")).toString(sourceId());
        const QString assetId = obj.value(QStringLiteral("asset_id")).toString();
        const CacheTier tier = parseTier(obj.value(QStringLiteral("tier")).toString());
        const qint64 received = static_cast<qint64>(obj.value(QStringLiteral("received")).toDouble(0));
        const qint64 total = static_cast<qint64>(obj.value(QStringLiteral("total")).toDouble(0));
        if (!assetId.isEmpty())
            emit assetProgress(evSourceId, assetId, tier, received, total);
        return;
    }

    if (event == QLatin1String("asset_failed")) {
        const QString evSourceId = obj.value(QStringLiteral("source_id")).toString(sourceId());
        const QString assetId = obj.value(QStringLiteral("asset_id")).toString();
        const CacheTier tier = parseTier(obj.value(QStringLiteral("tier")).toString());
        const QString reason = obj.value(QStringLiteral("reason")).toString();
        emit assetFailed(evSourceId, assetId, tier, reason);
        return;
    }

    if (event == QLatin1String("error")) {
        if (obj.value(QStringLiteral("code")).toString().startsWith(QLatin1String("schema_")))
            m_schemaErrorReported = true;
        // The next sync tries again: the iCloud menu shows it (syncOutcome), and no message does (#335).
        if (obj.value(QStringLiteral("reason")) == QLatin1String("sync_failed")) {
            emit debugLogLine(obj.value(QStringLiteral("message")).toString());
            return;
        }
        m_alreadyOpen = obj.value(QStringLiteral("code")) == QLatin1String("app_connected");
        m_lastErrorReason = m_alreadyOpen ? QStringLiteral("app_connected")
                                          : obj.value(QStringLiteral("reason")).toString();
        m_lastErrorFallback = obj.value(QStringLiteral("message")).toString();
        const QString message = localizedError(m_lastErrorReason, m_lastErrorFallback);
        if (message != m_lastErrorFallback)
            emit debugLogLine(m_lastErrorFallback);
        if (obj.value(QStringLiteral("code")) == QLatin1String("command_failed"))
            emit commandFailed(obj.value(QStringLiteral("id")).toInt(), message);
        if (!message.isEmpty())
            emit errorOccurred(message);
    }
}

QString ICloudSource::localizedAuthHint(const QString &hintCode, const QString &fallback) {
    if (hintCode == QLatin1String("adp_blocked"))
        return tr("Advanced Data Protection is blocking Chitra.");
    if (hintCode == QLatin1String("adp_web_access"))
        return tr("Advanced Data Protection is blocking Chitra. On your iPhone, turn on Settings → your name → iCloud → Access iCloud Data on the Web, then retry.");
    if (hintCode == QLatin1String("credentials_required"))
        return tr("Enter your Apple Account email and password.");
    if (hintCode == QLatin1String("enter_2fa_code"))
        return tr("Enter the 6-digit verification code sent to your trusted Apple device.");
    if (hintCode == QLatin1String("sign_in_first"))
        return tr("Sign in first.");
    return fallback;
}

QString ICloudSource::localizedError(const QString &reason, const QString &fallback) {
    if (reason == QLatin1String("app_connected"))
        return tr("Chitra is already open with this library.");
    if (reason == QLatin1String("remove_library"))
        return tr("Couldn’t remove the whole library from this computer. Chitra will try again the next time it starts.");
    if (reason == QLatin1String("account_locked"))
        return tr("This Apple Account is locked. Unlock it at iforgot.apple.com, then try again.");
    if (reason == QLatin1String("security_keys_unsupported"))
        return tr("Chitra doesn’t support signing in with security keys yet.");
    if (reason == QLatin1String("photos_not_enabled"))
        return tr("iCloud Photos is turned off for this Apple Account.");
    if (reason == QLatin1String("icloud_unreachable"))
        return tr("Couldn’t reach iCloud. Check your internet connection and try again.");
    if (reason == QLatin1String("invalid_credentials"))
        return tr("Incorrect Apple Account email or password.");
    if (reason == QLatin1String("legacy_2sa_unsupported"))
        return tr("Chitra needs two-factor authentication. Turn it on for your Apple Account, then sign in again.");
    if (reason == QLatin1String("invalid_2fa_code"))
        return tr("That code isn’t right. Try again.");
    if (reason == QLatin1String("sign_in_failed"))
        return tr("Couldn’t sign in to iCloud. See Diagnostics for details.");
    if (reason == QLatin1String("clear_library"))
        return tr("Couldn’t clear the old library. See Diagnostics for details.");
    return fallback;
}

void ICloudSource::clearAuthHint() {
    m_authHint.clear();
    m_authHintCode.clear();
    m_authHintFallback.clear();
}

QString ICloudSource::retranslateAuthHint() {
    m_authHint = localizedAuthHint(m_authHintCode, m_authHintFallback);
    return m_authHint;
}

QString ICloudSource::retranslateLastError() const {
    return localizedError(m_lastErrorReason, m_lastErrorFallback);
}

} // namespace chitra
