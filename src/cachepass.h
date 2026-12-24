// One pass over the cache limit (cachelimit.h): what the app runs shortly after a download, and
// a command that downloaded by itself (#500).

#pragma once

#include <QSet>
#include <QString>

#include <atomic>
#include <optional>

#include "cachelimit.h"
#include "thumbnailcap.h"

namespace chitra {

class CacheManager;

struct CachePass {
    ThumbnailDiskUsage usage; // after it
    CacheLimit limit;
    int evicted = 0; // Tier 2 files
    ThumbnailCapResult cap;
};

// The limit for what the cache holds now, from the disk the cache lives on.
CacheLimit cacheLimitFor(const std::optional<qint64> &fixedBytes, const QString &cacheRoot,
                         const ThumbnailDiskUsage &usage);

// Measures the cache, works out the limit from the disk, and evicts Tier 2 (LRU)
// and the oldest thumbnails only when they are over their share. Under the limit,
// a pass is one read of cache_entries on its own connection and one statvfs.
// fixedBytes: the user's limit, or unset for Auto. keep: files that stay whatever their share,
// as paths under the cache root.
CachePass enforceCacheLimit(CacheManager &cache, const QString &dbPath, const QString &dataDir,
                            const std::optional<qint64> &fixedBytes, const std::atomic<bool> *stopping = nullptr,
                            const QSet<QString> &keep = {});

} // namespace chitra
