// Async QQuickImageProvider backed by CacheManager, bounded QThreadPool, and byte-bounded QCache.

#pragma once

#include <QCache>
#include <QImage>
#include <QMutex>
#include <QQuickAsyncImageProvider>
#include <QThreadPool>

#include <functional>
#include <memory>

#include "types.h"

namespace chitra {

class CacheManager;
class CatalogDb;

class ThumbImageProvider : public QQuickAsyncImageProvider {
public:
    using FetchCallback = std::function<void(const QString &sourceId, const QString &assetId,
                                             CacheTier tier, bool highPriority)>;
    using CancelCallback = std::function<void(const QString &sourceId, const QString &assetId,
                                              CacheTier tier)>;

    ThumbImageProvider(CatalogDb *db, CacheManager *cache,
                       FetchCallback fetchCb, CancelCallback cancelCb);
    ~ThumbImageProvider() override;

    QQuickImageResponse *requestImageResponse(const QString &id, const QSize &requestedSize) override;

    void onAssetReady(const QString &sourceId, const QString &assetId,
                      CacheTier tier, const QString &localPath);
    void onAssetFailed(const QString &sourceId, const QString &assetId,
                       CacheTier tier, const QString &reason);
    void failAllWaitersForSource(const QString &sourceId);

    void clearMemoryCache();

    struct ResponseState;

private:
    struct WaiterEntry {
        QPointer<QQuickImageResponse> response;
        std::shared_ptr<ResponseState> state;
        QString sourceId;
        QString assetId;
        QString memKey;
        CacheTier tier = CacheTier::Thumb;
        bool isVideo = false;
    };

    QString resolveDiskPath(const LightAsset &asset, CacheTier tier) const;

    CatalogDb *m_db = nullptr;
    CacheManager *m_cache = nullptr;
    FetchCallback m_fetchCb;
    CancelCallback m_cancelCb;
    QThreadPool m_pool;

    // Byte-bounded decoded image cache (~192 MiB) so 50k browsing never bloats RAM.
    mutable QMutex m_memMutex;
    QCache<QString, QImage> m_memCache;

    QMutex m_waitMutex;
    QMultiHash<QString, WaiterEntry> m_waiters;
};

} // namespace chitra
