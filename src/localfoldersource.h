// Day-1 offline LocalFolderSource: recursively indexes a local directory into CatalogDb.

#pragma once

#include <QAtomicInt>
#include <QFileSystemWatcher>
#include <QString>
#include <QThreadPool>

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

private:
    void runScan();
    void watchDirectories(const QStringList &dirs);

    CatalogDb *m_db = nullptr;
    CacheManager *m_cache = nullptr;
    QString m_rootPath;
    QString m_sourceId;
    QString m_displayName;
    QFileSystemWatcher m_watcher;
    QThreadPool m_pool;
    QAtomicInt m_scanning{0};
    QAtomicInt m_cancelled{0};
};

} // namespace chitra
