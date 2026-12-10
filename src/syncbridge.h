// Out-of-process JSONL client for chitra-sync serve, implementing PhotoSource for iCloud Photos.

#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QProcess>
#include <QString>
#include <QStringList>

#include "photosource.h"

namespace chitra {

class CacheManager;
class CatalogDb;

class ICloudSource : public PhotoSource {
    Q_OBJECT
public:
    ICloudSource(CatalogDb *db, CacheManager *cache,
                 const QString &sessionDir, const QString &syncExecutable,
                 QObject *parent = nullptr);
    ~ICloudSource() override;

    QString sourceId() const override { return QStringLiteral("icloud"); }
    QString kind() const override { return QStringLiteral("icloud"); }
    QString displayName() const override { return QStringLiteral("iCloud Photos"); }

    bool isRunning() const { return m_process.state() == QProcess::Running; }
    QString authState() const { return m_authState; }
    QString authHint() const { return m_authHint; }
    QString appleId() const { return m_appleId; }

    void start(bool autoResume = true);
    void stop();

    void resumeAuth(const QString &appleId = QString());
    void signIn(const QString &appleId, const QString &password);
    void submit2FA(const QString &code);
    void signOut();

    void refresh() override;
    void refreshFull();
    void requestAsset(const QString &assetId, CacheTier tier, bool highPriority) override;
    void requestAssets(const QStringList &assetIds, CacheTier tier, bool highPriority) override;
    void cancelAssetRequests(const QStringList &assetIds, CacheTier tier) override;

signals:
    void debugLogLine(const QString &line);
    void processStopped();
    void albumsChanged();
    void locationsChanged();

private slots:
    void onReadyReadStdout();
    void onReadyReadStderr();
    void onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onProcessError(QProcess::ProcessError error);

private:
    void sendCommand(const QString &cmd, const QJsonObject &extra = {});
    void handleMessage(const QJsonObject &obj);

    CatalogDb *m_db = nullptr;
    CacheManager *m_cache = nullptr;
    QString m_sessionDir;
    QString m_syncExecutable;
    QProcess m_process;
    QByteArray m_stdoutBuffer;
    QByteArray m_stderrBuffer;
    int m_nextId = 1;
    bool m_stopping = false;
    bool m_schemaErrorReported = false;
    QString m_authState = QStringLiteral("offline");
    QString m_authHint;
    QString m_appleId;
};

} // namespace chitra
