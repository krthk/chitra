#include "syncbridge.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>

#include "cachemanager.h"
#include "catalogdb.h"

namespace chitra {

namespace {

CacheTier parseTier(const QString &tierStr) {
    if (tierStr == QLatin1String("display"))
        return CacheTier::Display;
    if (tierStr == QLatin1String("original"))
        return CacheTier::Original;
    return CacheTier::Thumb;
}

} // namespace

ICloudSource::ICloudSource(CatalogDb *db, CacheManager *cache,
                           const QString &sessionDir, const QString &syncExecutable,
                           QObject *parent)
    : PhotoSource(parent),
      m_db(db),
      m_cache(cache),
      m_sessionDir(sessionDir),
      m_syncExecutable(syncExecutable) {
    connect(&m_process, &QProcess::readyReadStandardOutput, this, &ICloudSource::onReadyReadStdout);
    connect(&m_process, &QProcess::readyReadStandardError, this, &ICloudSource::onReadyReadStderr);
    connect(&m_process, &QProcess::finished, this, &ICloudSource::onProcessFinished);
    connect(&m_process, &QProcess::errorOccurred, this, &ICloudSource::onProcessError);
}

ICloudSource::~ICloudSource() {
    stop();
}

void ICloudSource::start(bool autoResume) {
    if (m_process.state() != QProcess::NotRunning)
        return;
    if (m_syncExecutable.isEmpty() || !m_db || !m_cache) {
        m_authState = QStringLiteral("offline");
        emit authRequired(m_authState, QString());
        return;
    }

    m_stopping = false;
    m_stdoutBuffer.clear();

    const QStringList args = {
        QStringLiteral("serve"),
        QStringLiteral("--db"), m_db->dbPath(),
        QStringLiteral("--cache-dir"), m_cache->cacheRoot(),
        QStringLiteral("--session-dir"), m_sessionDir,
    };

    m_process.start(m_syncExecutable, args, QIODevice::ReadWrite);
    sendCommand(QStringLiteral("hello"), {{QStringLiteral("protocol"), 1}});
    if (autoResume) {
        m_authState = QStringLiteral("resuming");
        emit authRequired(m_authState, QString());
        sendCommand(QStringLiteral("auth_resume"),
                    m_appleId.isEmpty() ? QJsonObject{} : QJsonObject{{QStringLiteral("apple_id"), m_appleId}});
    }
}

void ICloudSource::stop() {
    if (m_process.state() == QProcess::NotRunning)
        return;
    m_stopping = true;
    sendCommand(QStringLiteral("shutdown"));
    m_process.closeWriteChannel();
    if (!m_process.waitForFinished(1500)) {
        m_process.terminate();
        if (!m_process.waitForFinished(1000))
            m_process.kill();
    }
}

void ICloudSource::resumeAuth(const QString &appleId) {
    if (!appleId.isEmpty())
        m_appleId = appleId.trimmed().toLower();
    if (!isRunning()) {
        start(true);
        return;
    }
    m_authState = QStringLiteral("resuming");
    emit authRequired(m_authState, QString());
    sendCommand(QStringLiteral("auth_resume"),
                m_appleId.isEmpty() ? QJsonObject{} : QJsonObject{{QStringLiteral("apple_id"), m_appleId}});
}

void ICloudSource::signIn(const QString &appleId, const QString &password) {
    m_appleId = appleId.trimmed().toLower();
    // Do NOT send auth_resume when starting for an explicit login, or its response
    // can race with auth_login and clobber needs_2fa.
    if (!isRunning())
        start(false);
    sendCommand(QStringLiteral("auth_login"), {
        {QStringLiteral("apple_id"), m_appleId},
        {QStringLiteral("password"), password},
    });
}

void ICloudSource::submit2FA(const QString &code) {
    if (!isRunning())
        return;
    sendCommand(QStringLiteral("auth_2fa"), {
        {QStringLiteral("code"), code.trimmed()},
    });
}

void ICloudSource::refresh() {
    if (!isRunning()) {
        start(true);
        return;
    }
    sendCommand(QStringLiteral("sync_start"), {{QStringLiteral("mode"), QStringLiteral("incremental")}});
}

void ICloudSource::refreshFull() {
    if (!isRunning())
        start(true);
    sendCommand(QStringLiteral("sync_start"), {{QStringLiteral("mode"), QStringLiteral("full")}});
}

void ICloudSource::requestAsset(const QString &assetId, CacheTier tier, bool highPriority) {
    if (!assetId.isEmpty())
        requestAssets({assetId}, tier, highPriority);
}

void ICloudSource::requestAssets(const QStringList &assetIds, CacheTier tier, bool highPriority) {
    if (!isRunning() || assetIds.isEmpty())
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

void ICloudSource::cancelAssetRequests(const QStringList &assetIds, CacheTier tier) {
    if (!isRunning() || assetIds.isEmpty())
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
    if (m_process.state() == QProcess::NotRunning)
        return;
    QJsonObject payload = extra;
    payload.insert(QStringLiteral("id"), m_nextId++);
    payload.insert(QStringLiteral("cmd"), cmd);
    QByteArray line = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    line.append('\n');
    m_process.write(line);
}

void ICloudSource::onReadyReadStdout() {
    m_stdoutBuffer.append(m_process.readAllStandardOutput());
    while (true) {
        const int nl = m_stdoutBuffer.indexOf('\n');
        if (nl < 0)
            break;
        const QByteArray raw = m_stdoutBuffer.left(nl).trimmed();
        m_stdoutBuffer.remove(0, nl + 1);
        if (raw.isEmpty())
            continue;
        QJsonParseError err;
        const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
        if (err.error == QJsonParseError::NoError && doc.isObject())
            handleMessage(doc.object());
    }
}

void ICloudSource::onReadyReadStderr() {
    const QString text = QString::fromUtf8(m_process.readAllStandardError());
    for (const QString &line : text.split(QLatin1Char('\n'), Qt::SkipEmptyParts))
        emit debugLogLine(line);
}

void ICloudSource::onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus) {
    if (m_stopping)
        return;
    m_authState = QStringLiteral("offline");
    emit authRequired(m_authState, QString());
    emit syncProgress(sourceId(), 0, 0, QStringLiteral("idle"));
    emit processStopped();
    if (exitStatus != QProcess::NormalExit || exitCode != 0)
        emit errorOccurred(QStringLiteral("chitra-sync exited (%1)").arg(exitCode));
}

void ICloudSource::onProcessError(QProcess::ProcessError error) {
    if (m_stopping)
        return;
    m_authState = QStringLiteral("offline");
    emit authRequired(m_authState, QString());
    emit syncProgress(sourceId(), 0, 0, QStringLiteral("idle"));
    emit processStopped();
    emit errorOccurred(QStringLiteral("chitra-sync process error (%1)").arg(static_cast<int>(error)));
}

void ICloudSource::handleMessage(const QJsonObject &obj) {
    const QString event = obj.value(QStringLiteral("event")).toString();

    if (event == QLatin1String("auth_state")) {
        m_authState = obj.value(QStringLiteral("state")).toString(QStringLiteral("offline"));
        m_authHint = obj.value(QStringLiteral("hint")).toString();
        if (const QString aid = obj.value(QStringLiteral("apple_id")).toString(); !aid.isEmpty())
            m_appleId = aid;
        emit authRequired(m_authState, m_authHint);
        if (m_authState == QLatin1String("authenticated"))
            refresh();
        return;
    }

    if (event == QLatin1String("sync_progress")) {
        const int synced = obj.value(QStringLiteral("synced")).toInt();
        const int total = obj.value(QStringLiteral("total")).toInt();
        const QString phase = obj.value(QStringLiteral("phase")).toString();
        emit syncProgress(sourceId(), synced, total, phase);
        return;
    }

    if (event == QLatin1String("catalog_batch")) {
        emit catalogChanged();
        return;
    }

    if (event == QLatin1String("asset_ready")) {
        const QString assetId = obj.value(QStringLiteral("asset_id")).toString();
        const CacheTier tier = parseTier(obj.value(QStringLiteral("tier")).toString());
        const QString relPath = obj.value(QStringLiteral("rel_path")).toString();
        const QString cacheKey = obj.value(QStringLiteral("cache_key")).toString(
            sourceId() + QLatin1Char('|') + assetId);

        QString absPath;
        if (m_cache && !relPath.isEmpty())
            absPath = m_cache->registerExistingFile(cacheKey, tier, relPath);
        if (!absPath.isEmpty())
            emit assetReady(sourceId(), assetId, tier, absPath);
        else
            emit assetFailed(sourceId(), assetId, tier, QStringLiteral("Cached file missing"));
        return;
    }

    if (event == QLatin1String("asset_failed")) {
        const QString assetId = obj.value(QStringLiteral("asset_id")).toString();
        const CacheTier tier = parseTier(obj.value(QStringLiteral("tier")).toString());
        const QString reason = obj.value(QStringLiteral("reason")).toString();
        emit assetFailed(sourceId(), assetId, tier, reason);
        return;
    }

    if (event == QLatin1String("error")) {
        const QString message = obj.value(QStringLiteral("message")).toString();
        if (!message.isEmpty())
            emit errorOccurred(message);
    }
}

} // namespace chitra
