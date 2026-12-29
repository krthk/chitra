// Async QQuickImageProvider backed by CacheManager, bounded QThreadPool, and byte-bounded QCache.

#pragma once

#include <QCache>
#include <QImage>
#include <QMutex>
#include <QQuickAsyncImageProvider>
#include <QThreadPool>

#include <functional>
#include <memory>
#include <mutex>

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
    // Whether an image that hasn't been cancelled still waits for this download.
    bool hasLiveWaiter(const QString &sourceId, const QString &assetId, CacheTier tier) const;
    QStringList failAllWaitersForSource(const QString &sourceId);
    QStringList failWaitersForSourceTier(const QString &sourceId, CacheTier tier,
                                         const QString &reason);

    // Decoded images are kept in memory so scrolling back or stepping back in the
    // viewer doesn't decode again. Grid thumbnails get a byte budget that the
    // grid sizes from what it shows (setThumbnailBudget); viewer images get a
    // separate 96 MiB budget (48 MiB per image, keeping full-size 4K 16:9 and
    // 4:3 photos — Q53, #545), dropped when the viewer closes.
    static constexpr qint64 kDefaultThumbBudgetBytes = 24 * 1024 * 1024;
    static constexpr qint64 kMinThumbBudgetBytes = 8 * 1024 * 1024;
    static constexpr qint64 kMaxThumbBudgetBytes = 128 * 1024 * 1024;
    static constexpr qint64 kDisplayBudgetBytes = 96 * 1024 * 1024;
    // Decode thread-pool priority: viewer display (2) > lightweight grid previews (1) > cached thumbnails (0).
    static constexpr int decodePriority(CacheTier tier) {
        return tier == CacheTier::Display ? 2 : (tier == CacheTier::Preview ? 1 : 0);
    }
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

    // Neighbour read-ahead (F1.2). Once the viewer settles on the photo at `currentUrl`, the
    // backend names its neighbours, the one the user is stepping towards first, each with
    // the URL the viewer will ask for it by. One at a time, behind every other image, each
    // is decoded from the disk cache at the size the viewer last asked for, so stepping
    // onto it shows it at once. One that isn't on disk is only fetched, at normal priority;
    // the read-ahead never cancels anything. A decode is kept only if the viewer is still on
    // the same photo at the same size, and only if it fits beside the photo on screen (and,
    // for the second, beside the first), so it never evicts them. Each call replaces the
    // pair; call with none to drop it.
    struct DisplayPrefetch {
        QString url;
        LightAsset asset;
    };
    void prefetchDisplay(const QString &currentUrl, const QVector<DisplayPrefetch> &neighbours);
    // Whether the asset is one of the pair, so a fetch it asked for is still worth sending.
    bool wantsReadAhead(const QString &sourceId, const QString &assetId);
    // Whether any of the pair is still to be read, or a read is running.
    bool readAheadPending();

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

    QString resolveDiskPath(const LightAsset &asset, CacheTier tier);
    // Where images are looked up: a read-only connection of their own, so they never wait for
    // what the GUI thread or a write does on the shared one. That one if it can't be opened.
    const CatalogDb *reader();
    void startPrefetchLocked();
    void runPrefetch();
    void readAhead(const DisplayPrefetch &item, const QSize &requested, quint64 gen);
    qint64 keptBesidePrefetchLocked(const QString &memKey, const QSize &target);

    CatalogDb *m_db = nullptr;
    CacheManager *m_cache = nullptr;
    std::once_flag m_readerOnce; // opened by the first request, not at startup on the GUI thread
    std::unique_ptr<CatalogDb> m_reader;
    FetchCallback m_fetchCb;
    CancelCallback m_cancelCb;
    QThreadPool m_pool;

    // Byte-bounded decoded image caches; m_memMutex guards all four.
    mutable QMutex m_memMutex;
    QCache<QString, QImage> m_memCache;      // grid thumbnails and previews
    QCache<QString, QImage> m_displayCache;  // viewer images
    QCache<QString, QString> m_thumbPaths;   // checksum -> disk path (bounded; avoids SQL re-lookups on resize/zoom)
    QCache<QString, QString> m_previewPaths; // checksum -> preview disk path (bounded; avoids getAsset SQL lookups)
    int m_displayReleases = 0;              // times m_displayCache was emptied: what was asked for before isn't kept

    mutable QMutex m_waitMutex;
    QMultiHash<QString, WaiterEntry> m_waiters;

    // Neighbour read-ahead, guarded by m_prefetchMutex. Taken before m_memMutex when both
    // are held, so a decode lands in the cache only while its pair is still wanted.
    QMutex m_prefetchMutex;
    QSize m_viewerRequestSize;             // the size the viewer last asked a display image at
    quint64 m_prefetchGen = 0;             // bumped whenever the pair is replaced or dropped
    QString m_prefetchCurrent;             // image id of the photo on screen
    QVector<DisplayPrefetch> m_prefetchPair; // ahead, then behind
    int m_prefetchNext = 0;                // the next of the pair to read
    bool m_prefetchRunning = false;        // a read is queued or running on the pool
};

} // namespace chitra
