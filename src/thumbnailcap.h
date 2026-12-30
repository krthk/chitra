// Cap on Tier 1 thumbnail disk use (F0.8c, Q14). Over their share of the cache limit (cachelimit.h) the oldest photos'
// thumbnails are removed; ThumbImageProvider then asks the sidecar again when one scrolls into view.

#pragma once

#include <QSet>
#include <QString>
#include <QtGlobal>

#include <atomic>

namespace chitra {

struct ThumbnailDiskUsage {
    qint64 thumbBytes = 0;
    qint64 previewBytes = 0; // retained previews plus bounded preparation working copies
    int previewFiles = 0;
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

    // Sums the cache_entries tiers on a connection of its own, so the GUI thread's
    // CatalogDb is never held for it. Call off the GUI thread.
    static ThumbnailDiskUsage measure(const QString &dbPath);

    // Keeps the thumbnails of the newest photos while they fit in capBytes * kLowWatermark, and removes those no photo
    // refers to, then the oldest. The newest calendar year's always stay, whatever the cap, and so do files whose path under
    // cacheRoot is in `keep`. Does nothing when all fit in capBytes.
    //
    // Only rows of tier 'thumb' whose file is under <cacheRoot>/thumbs/ are touched, and none rewritten since the scan (by
    // chitra-sync refetching it). Call off the GUI thread; it reads the whole cache_entries table (~1.3 s at 300k).
    static ThumbnailCapResult enforce(const QString &dbPath, const QString &cacheRoot, qint64 capBytes,
                                      const std::atomic<bool> *cancel = nullptr, const QSet<QString> &keep = {});
};

} // namespace chitra
