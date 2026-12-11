// Optional cap on Tier 1 thumbnail disk use (F0.8c, owner decision Q14 in docs/product.md).
//
// By default every grid thumbnail stays on disk, so scrolling is instant even
// offline. With a cap, the newest photos' thumbnails stay and the oldest are
// removed from the cache; ThumbImageProvider then finds no file and asks the
// sidecar again (fetch_assets) when one scrolls into view.

#pragma once

#include <QString>
#include <QtGlobal>

#include <atomic>
#include <optional>

namespace chitra {

struct ThumbnailDiskUsage {
    qint64 thumbBytes = 0;
    int thumbFiles = 0;
    qint64 originalsBytes = 0; // Tier 2: display + video + original, as CacheManager evicts it
    bool ok = false;
};

struct ThumbnailCapResult {
    ThumbnailDiskUsage before;
    qint64 bytesAfter = 0;
    int filesAfter = 0;
    int evicted = 0;
    qint64 evictedBytes = 0;
    // When the pass ran: local_day (YYYYMMDD) of the oldest photo whose thumbnail
    // was kept; no thumbnail from that day on was removed. 0 otherwise.
    int keptSinceDay = 0;
    bool ran = false; // the cache was over the cap, so it was scanned
    QString error;
};

class ThumbnailCap {
public:
    // Over the cap, eviction goes down to this fraction of it, so browsing old
    // years refetches a batch before the next pass rather than one by one.
    static constexpr double kLowWatermark = 0.9;

    // cache/thumbnail_cap_gb in dataDir/settings.ini: a positive number of GB, or
    // unset (the default) for no cap. Anything else also means no cap.
    // TODO(F0.4): move to ~/.config/chitra/config.toml as cache.thumbnail_cap_gb.
    static std::optional<qint64> readCapBytes(const QString &dataDir);

    // Sums the cache_entries tiers on a connection of its own, so the GUI thread's
    // CatalogDb is never held for it. Call off the GUI thread.
    static ThumbnailDiskUsage measure(const QString &dbPath);

    // Keeps thumbnails newest-first (by the capture day of the photos that use
    // them) while they fit in capBytes * kLowWatermark, and removes the rest,
    // oldest first. Thumbnails of the newest calendar year in the library are
    // always kept, whatever the cap. Thumbnails no photo refers to go first.
    //
    // Only Tier 1 rows (tier = 'thumb') whose file is under <cacheRoot>/thumbs/
    // are touched: never display images, originals, or any catalog table, and a
    // row rewritten since the scan (by chitra-sync refetching it) is left alone.
    // Does nothing when the thumbnails already fit in capBytes. Call off the GUI
    // thread; it reads the whole cache_entries table (~1.3 s at 300k).
    static ThumbnailCapResult enforce(const QString &dbPath, const QString &cacheRoot, qint64 capBytes,
                                      const std::atomic<bool> *cancel = nullptr);
};

} // namespace chitra
