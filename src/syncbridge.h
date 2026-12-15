// Out-of-process JSONL client for chitra-sync serve, implementing PhotoSource for iCloud Photos.

#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

#include "photosource.h"

namespace chitra {

// Sync Protocol version this UI speaks (docs/sync-protocol.md).
inline constexpr int kSyncProtocolVersion = 7;

// The iCloud writes the sidecar says the UI may offer right now (`capabilities` event).
// Everything is off until a v2 sidecar says otherwise, and again whenever it stops.
struct SyncCapabilities {
    bool favorite = false;
    bool hide = false;
    bool remove = false; // canDelete
    bool upload = false;
    bool albums = false;

    bool operator==(const SyncCapabilities &o) const {
        return favorite == o.favorite && hide == o.hide && remove == o.remove
            && upload == o.upload && albums == o.albums;
    }
    bool operator!=(const SyncCapabilities &o) const { return !(*this == o); }
};

class CacheManager;
class CatalogDb;

class ICloudSource : public PhotoSource {
    Q_OBJECT
public:
    ICloudSource(CatalogDb *db, CacheManager *cache,
                 const QString &sessionDir, const QString &syncExecutable,
                 bool icloudWrites = false, QObject *parent = nullptr);
    ~ICloudSource() override;

    QString sourceId() const override { return QStringLiteral("icloud"); }
    QString kind() const override { return QStringLiteral("icloud"); }
    QString displayName() const override { return QStringLiteral("iCloud Photos"); }

    bool isRunning() const { return m_process.state() == QProcess::Running; }
    QString authState() const { return m_authState; }
    QString authHint() const { return m_authHint; }
    QString appleId() const { return m_appleId; }
    SyncCapabilities capabilities() const { return m_capabilities; }

    void start(bool autoResume = true);
    void stop();

    void resumeAuth(const QString &appleId = QString());
    void signIn(const QString &appleId, const QString &password);
    void submit2FA(const QString &code);
    void signOut();
    // Answers `account_mismatch`: replace the other account's library with the new one's.
    void clearLibrary();

    void refresh() override;
    // Pause Sync: while paused, refresh() never starts a catalog sync, and pausing stops a
    // running one at its next checkpoint. Downloads (thumbnails, viewer) keep working.
    void setSyncPaused(bool paused);
    bool syncPaused() const { return m_syncPaused; }
    void requestAsset(const QString &assetId, CacheTier tier, bool highPriority) override;
    void requestAssets(const QStringList &assetIds, CacheTier tier, bool highPriority) override;
    void cancelAssetRequests(const QStringList &assetIds, CacheTier tier) override;
    bool requestVideoStream(const QString &assetId);
    void cancelVideoStream();
    bool setFavorite(const QString &assetId, bool favorite);
    bool deleteAsset(const QString &assetId);

signals:
    void assetRequestsCancelled(const QStringList &assetIds, CacheTier tier);
    void debugLogLine(const QString &line);
    // Nothing requested so far will arrive: the sidecar stopped or the user signed out.
    void workStopped();
    void libraryCleared();
    void albumsChanged();
    void locationsChanged();
    void capabilitiesChanged();
    void favoriteFinished(bool ok);
    void deleteFinished(bool ok);
    // Empty URL requests the existing complete-download fallback.
    void videoStreamReady(const QString &sourceId, const QString &assetId, const QString &url);

private slots:
    void onReadyReadStdout();
    void onReadyReadStderr();
    void onProcessFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onProcessError(QProcess::ProcessError error);

private:
    void sendCommand(const QString &cmd, const QJsonObject &extra = {});
    void handleMessage(const QJsonObject &obj);
    void setCapabilities(const SyncCapabilities &caps);
    void finishFavorite(bool ok);
    void finishDelete(bool ok);

    CatalogDb *m_db = nullptr;
    CacheManager *m_cache = nullptr;
    QString m_sessionDir;
    QString m_syncExecutable;
    QProcess m_process;
    QByteArray m_stdoutBuffer;
    QByteArray m_stderrBuffer;
    int m_nextId = 1;
    int m_favoriteRequest = 0;
    QString m_favoriteAsset;
    bool m_favoriteValue = false;
    QTimer m_favoriteTimer;
    int m_deleteRequest = 0;
    QString m_deleteAsset;
    QTimer m_deleteTimer;
    int m_videoStreamRequest = 0;
    bool m_videoStreaming = false;
    bool m_stopping = false;
    bool m_schemaErrorReported = false;
    QString m_authState = QStringLiteral("offline");
    QString m_authHint;
    QString m_appleId;
    bool m_icloudWrites = false;
    bool m_syncPaused = false;
    SyncCapabilities m_capabilities;
};

} // namespace chitra
