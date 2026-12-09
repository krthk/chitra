// Day-1 offline LocalFolderSource: recursively indexes a local directory into CatalogDb.

#pragma once

#include <QAtomicInt>
#include <QFileSystemWatcher>
#include <QHash>
#include <QMutex>
#include <QSet>
#include <QString>
#include <QThreadPool>
#include <QTimer>

#include "photosource.h"

namespace chitra {

class CacheManager;
class CatalogDb;

class LocalFolderSource : public PhotoSource {
    Q_OBJECT
public:
    LocalFolderSource(CatalogDb *db, CacheManager *cache,
                      const QString &rootPath, QObject *parent = nullptr);
    ~LocalFolderSource() override;

    QString sourceId() const override { return m_sourceId; }
    QString kind() const override { return QStringLiteral("local"); }
    QString displayName() const override { return m_displayName; }
    QString rootPath() const { return m_rootPath; }

    static QString makeSourceId(const QString &rootPath);
    static bool isSupportedMediaFile(const QString &filePath, bool *isVideoOut = nullptr);

    void refresh() override;
    void requestAsset(const QString &assetId, CacheTier tier, bool highPriority) override;
    void cancelAssetRequests(const QStringList &assetIds, CacheTier tier) override;

private:
    struct ScannedMeta {
        qint64 mtimeMs = 0;
        qint64 size = 0;
        int width = 0;
        int height = 0;
        qint64 captureEpochMs = 0;
    };

    void runScan();
    void watchDirectories(const QStringList &dirs);

    CatalogDb *m_db = nullptr;
    CacheManager *m_cache = nullptr;
    QString m_rootPath;
    QString m_sourceId;
    QString m_displayName;
    QFileSystemWatcher m_watcher;
    QTimer m_rescanDebounce;
    QThreadPool m_pool;
    QAtomicInt m_scanning{0};
    QAtomicInt m_rescanPending{0};
    QAtomicInt m_cancelled{0};

    QMutex m_scanCacheMutex;
    QHash<QString, ScannedMeta> m_scanCache;

    QMutex m_requestMutex;
    QSet<QString> m_inFlightAssets;
    QSet<QString> m_cancelledAssets;
    QSet<QString> m_failedThumbKeys;
};

} // namespace chitra
