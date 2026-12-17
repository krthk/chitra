// Async QQuickImageProvider backed by CacheManager, bounded QThreadPool, and byte-bounded QCache.

#pragma once

#include <QCache>
#include <QHash>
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
    // `normalOnly`: withdraw only demand made at normal priority (see prefetchDisplay).
    using CancelCallback = std::function<void(const QString &sourceId, const QString &assetId,
                                              CacheTier tier, bool normalOnly)>;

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

    // Neighbour read-ahead (F1.2): decodes the viewer's neighbours' display images
    // (nearest first, each with the URL the viewer will ask for it by) into the viewer
    // cache at the size the viewer last asked for, so stepping onto one shows it at once.
    // One at a time, behind every other image, so the photo on screen never waits; and
    // only as many as fit beside it in the cache, so a far neighbour never pushes out a
    // near one. A neighbour with no display image on disk is fetched at normal priority.
    // Each call replaces the last one's window: queued decodes are dropped, and the
    // read-ahead withdraws its own demand for photos that left it (a normal-priority
    // cancel, which leaves alone any fetch someone asked for at high priority: the photo
    // on screen, a clipboard copy, a drag). Call with none to stop.
    struct DisplayPrefetch {
        QString url;
        LightAsset asset;
        bool fetched = false; // asked of the sidecar for this read-ahead
    };
    void prefetchDisplay(const QVector<DisplayPrefetch> &neighbours);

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
    void restartPrefetchLocked();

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

    // Neighbour read-ahead, guarded by m_prefetchMutex. Taken before m_memMutex when
    // both are held, so a decode lands in the cache only while its window is current.
    QMutex m_prefetchMutex;
    QSize m_viewerRequestSize;                       // requested size of the newest viewer image
    quint64 m_prefetchGen = 0;                       // bumped by every new window
    QVector<DisplayPrefetch> m_prefetchWindow;       // the current window, nearest first
    QVector<DisplayPrefetch> m_prefetchQueue;        // still to read, nearest first
    qint64 m_prefetchWindowBytes = 0;                // decoded bytes the window already holds
    bool m_prefetchFull = false;                     // the cache can't take a farther neighbour
    bool m_prefetchRunning = false;                  // a pool thread works through the queue
};

} // namespace chitra
