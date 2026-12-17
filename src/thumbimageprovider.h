// Async QQuickImageProvider backed by CacheManager, bounded QThreadPool, and byte-bounded QCache.

#pragma once

#include <QCache>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QQuickAsyncImageProvider>
#include <QSet>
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

    bool onAssetReady(const QString &sourceId, const QString &assetId,
                      CacheTier tier, const QString &localPath);
    void onAssetFailed(const QString &sourceId, const QString &assetId,
                       CacheTier tier, const QString &reason);
    QStringList failAllWaitersForSource(const QString &sourceId);
    QStringList failWaitersForSourceTier(const QString &sourceId, CacheTier tier,
                                         const QString &reason);

    // Decoded images are kept in memory so scrolling back or stepping back in the
    // viewer doesn't decode again. Grid thumbnails get a byte budget that the
    // grid sizes from what it shows (setThumbnailBudget); viewer images get a
    // small separate one, dropped when the viewer closes.
    static constexpr qint64 kDefaultThumbBudgetBytes = 24 * 1024 * 1024;
    static constexpr qint64 kMinThumbBudgetBytes = 8 * 1024 * 1024;
    static constexpr qint64 kMaxThumbBudgetBytes = 128 * 1024 * 1024;
    static constexpr qint64 kDisplayBudgetBytes = 48 * 1024 * 1024;
    void setThumbnailBudget(qint64 bytes);
    qint64 thumbnailBudget() const;
    // Drops thumbnails decoded for a square tile of this many device pixels.
    int dropThumbnailsOfSize(int tilePixels);
    void releaseDisplayCache();
    void clearMemoryCache();
    // Bytes of decoded images held in memory, thumbnails and viewer images.
    qint64 memoryCacheBytes() const;
    qint64 thumbnailCacheBytes() const;
    qint64 displayCacheBytes() const;

    // Neighbour prefetch (F1.2): decodes the viewer's neighbours' display images
    // (`urls`, nearest first) into the viewer cache at the size the viewer last asked
    // for, so stepping onto one shows it at once. One neighbour at a time, behind every
    // other image, so the photo on screen never waits for them. A neighbour with no
    // display image on disk is asked of the sidecar at normal priority, which it serves
    // after anything the user waits for. Each call replaces the last one's window:
    // queued decodes are dropped and downloads asked for photos that left it are
    // cancelled, except `currentKey`'s (the photo now on screen). Call with no urls to
    // stop.
    void prefetchDisplay(const QStringList &urls, const QString &currentKey);

    struct ResponseState;

private:
    struct WaiterEntry {
        std::shared_ptr<ResponseState> state; // reaches the response safely from any thread
        QString sourceId;
        QString assetId;
        QString memKey;
        CacheTier tier = CacheTier::Thumb;
        bool isVideo = false;
        // Zoomed-viewer region: normalized displayed rect, decoded at regionOut.
        bool region = false;
        double regionX = 0;
        double regionY = 0;
        double regionW = 0;
        double regionH = 0;
        QSize regionOut;
    };

    QQuickImageResponse *requestRegion(const QString &key, const QString &sourceId,
                                       const QString &assetId, const QString &query,
                                       const QSize &requestedSize);

    QString resolveDiskPath(const LightAsset &asset, CacheTier tier) const;
    void runPrefetch();
    void queuePrefetchLocked(const QString &imageId);
    void forgetPrefetchFetches(const QString &sourceId);

    CatalogDb *m_db = nullptr;
    CacheManager *m_cache = nullptr;
    FetchCallback m_fetchCb;
    CancelCallback m_cancelCb;
    QThreadPool m_pool;

    // Byte-bounded decoded image caches; m_memMutex guards both.
    mutable QMutex m_memMutex;
    QCache<QString, QImage> m_memCache;     // grid thumbnails
    QCache<QString, QImage> m_displayCache; // viewer images

    QMutex m_waitMutex;
    QMultiHash<QString, WaiterEntry> m_waiters;

    // Neighbour prefetch, guarded by m_prefetchMutex.
    QMutex m_prefetchMutex;
    QSize m_viewerRequestSize;              // requested size of the newest viewer image
    QHash<QString, QString> m_prefetchWanted; // composite key -> image id, the current window
    QStringList m_prefetchQueue;            // image ids still to decode, nearest first
    QSet<QString> m_prefetchFetching;       // composite keys asked of the sidecar
    bool m_prefetchRunning = false;         // a pool thread is working through the queue
};

} // namespace chitra
