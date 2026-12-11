// One disk limit for every cached photo file: thumbnails plus Tier 2 (display,
// video and original). Auto by default, sized from the cache disk, and lowered
// when that disk fills up.
//
// The limit is min(ceiling, cache + free - reserve), never below kFloorBytes:
// - ceiling: the user's fixed cache/limit_gb, or Auto = kAutoDiskShare of the disk;
// - cache + free - reserve: how big the cache could be while kReserveDiskShare of
//   the disk stays free. The cache's own size is part of it, so growing the cache
//   doesn't move the limit; only other files filling the disk do.
// Thumbnails may take up to kThumbShare of the limit (ThumbnailCap keeps the
// newest); Tier 2 gets the rest.

#pragma once

#include <QString>
#include <QtGlobal>

#include <optional>

namespace chitra {

struct CacheLimit {
    qint64 limitBytes = 0;
    qint64 thumbCapBytes = 0;
    qint64 tier2BudgetBytes = 0;
    bool lowDisk = false; // free disk space lowered the limit below its ceiling
};

namespace cachelimit {

constexpr qint64 kGiB = 1024LL * 1024 * 1024;
constexpr qint64 kFloorBytes = 2 * kGiB;
constexpr qint64 kUnknownDiskBytes = 10 * kGiB; // Auto when the disk size can't be read
constexpr double kAutoDiskShare = 0.10;
constexpr double kReserveDiskShare = 0.10;
constexpr double kThumbShare = 0.75;
constexpr int kMaxFixedGb = 1000;

// cache/limit_gb in dataDir/settings.ini: a positive number of GB, or unset (Auto).
// TODO(F0.4): move to ~/.config/chitra/config.toml as cache.limit_gb.
std::optional<qint64> readFixedBytes(const QString &dataDir);
// Saves gb (clamped to 1..kMaxFixedGb), or removes the key for Auto when gb <= 0.
void writeFixedGb(const QString &dataDir, int gb);

// Off only with CHITRA_CACHE_DISK_GUARD=0, which bin/bench sets: its fixture's catalog
// records ~13 GB of thumbnails, more than a CI runner's disk has room for, and the
// bench measures browsing, not eviction.
bool diskGuardEnabled();

// diskTotal <= 0 means the disk size is unknown (Auto falls back to kUnknownDiskBytes);
// diskFree < 0 means free space is unknown, and the low-disk guard is skipped.
// Existing previews/working copies count toward disk use and are reserved before
// assigning evictable thumbnail and Tier 2 room. Existing previews are never evicted.
CacheLimit compute(std::optional<qint64> fixedBytes, qint64 diskTotal, qint64 diskFree, qint64 thumbBytes,
                   qint64 tier2Bytes, qint64 previewBytes = 0);

} // namespace cachelimit
} // namespace chitra
