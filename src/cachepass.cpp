#include "cachepass.h"

#include <QDir>
#include <QSettings>
#include <QStorageInfo>

#include "cachemanager.h"

namespace chitra {

CacheLimit cacheLimitFor(const std::optional<qint64> &fixedBytes, const QString &cacheRoot,
                         const ThumbnailDiskUsage &usage) {
    const QStorageInfo disk(cacheRoot);
    const bool known = disk.isValid() && disk.isReady();
    const qint64 free = known && cachelimit::diskGuardEnabled() ? disk.bytesAvailable() : -1;
    return cachelimit::compute(fixedBytes, known ? disk.bytesTotal() : 0, free, usage.thumbBytes,
                               usage.originalsBytes, usage.previewBytes);
}

CachePass enforceCacheLimit(CacheManager &cache, const QString &dbPath, const QString &dataDir,
                            const std::optional<qint64> &fixedBytes, const std::atomic<bool> *stopping,
                            const QSet<QString> &keep) {
    CachePass pass;
    pass.usage = ThumbnailCap::measure(dbPath);
    pass.limit = cacheLimitFor(fixedBytes, cache.cacheRoot(), pass.usage);
    cache.setOriginalsBudgetBytes(pass.limit.tier2BudgetBytes);
    // The shared catalog connection (and its mutex) is only taken when Tier 2 is over.
    if (!pass.usage.ok || pass.usage.originalsBytes > pass.limit.tier2BudgetBytes)
        pass.evicted = cache.enforceOriginalsBudget({}, std::nullopt, keep);
    if (pass.usage.ok && pass.usage.thumbBytes > pass.limit.thumbCapBytes)
        pass.cap = ThumbnailCap::enforce(dbPath, cache.cacheRoot(), pass.limit.thumbCapBytes, stopping, keep);
    // Internal state for Diagnostics after a restart, written here rather than on the GUI thread.
    if (pass.cap.ran && pass.cap.keptSinceDay > 0)
        QSettings(QDir(dataDir).filePath(QStringLiteral("settings.ini")), QSettings::IniFormat)
            .setValue(QStringLiteral("cache/thumbnails_kept_since_day"), pass.cap.keptSinceDay);
    if (!pass.usage.ok || pass.evicted > 0 || pass.cap.evicted > 0 || pass.cap.ran)
        pass.usage = ThumbnailCap::measure(dbPath);
    return pass;
}

} // namespace chitra
