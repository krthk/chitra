#include "thumbnailcap.h"

#include <QDir>
#include <QFile>
#include <QVector>

#include <climits>

#include "cachemanager.h"
#include "catalogdb.h"
#include "sqlstatement.h"

namespace chitra {

namespace {

constexpr int kDeleteBatch = 256;

struct Victim {
    QString key;
    QString relPath;
    qint64 size = 0;
    qint64 lastAccess = 0;
    bool referenced = false;
};

// Only files inside <cacheRoot>/thumbs/ can be removed, whatever a row says.
QString thumbnailFile(const QString &cacheRoot, const QString &relPath) {
    if (!relPath.startsWith(QLatin1String("thumbs/")) || relPath.contains(QLatin1String("..")))
        return {};
    const QString thumbsDir = QDir::cleanPath(cacheRoot + QLatin1String("/thumbs"));
    const QString abs = QDir::cleanPath(cacheRoot + QLatin1Char('/') + relPath);
    return abs.startsWith(thumbsDir + QLatin1Char('/')) ? abs : QString();
}

// Deletes the rows that still match the scan and then their files. Returns
// false if the database stayed busy, so the pass stops and the next one retries.
bool removeBatch(SqlConnection &writer, CacheManager &previews, const QString &cacheRoot, const QVector<Victim> &batch,
                 ThumbnailCapResult *result) {
    // Decode/save before taking the eviction write lock. A failed preview write
    // must not remove the last recognizable copy of a healthy photo.
    for (const Victim &v : batch) {
        const QString file = thumbnailFile(cacheRoot, v.relPath);
        if (v.referenced && !file.isEmpty()
            && previews.ensurePreview(v.key, file).isEmpty()
            && !CacheManager::decodeImage(file, QSize(192, 192), Qt::KeepAspectRatio).isNull()) {
            result->error = QStringLiteral("Could not preserve a thumbnail preview");
            return false;
        }
    }
    if (!writer.exec("BEGIN IMMEDIATE;")) {
        result->error = writer.error();
        return false;
    }
    SqlStatement del(writer.db,
                     "DELETE FROM cache_entries WHERE cache_key = ?1 AND tier = 'thumb' "
                     "AND rel_path = ?2 AND last_access_epoch_ms = ?3;");
    QStringList files;
    qint64 bytes = 0;
    for (const Victim &v : batch) {
        const QString file = thumbnailFile(cacheRoot, v.relPath);
        if (file.isEmpty())
            continue;
        del.again();
        if (!del.bind(v.key, v.relPath, v.lastAccess).run()) {
            result->error = writer.error();
            writer.exec("ROLLBACK;");
            return false;
        }
        // No change: chitra-sync rewrote the row (a fresh download) since the scan.
        if (sqlite3_changes(writer.db) == 1) {
            files << file;
            bytes += v.size;
        }
    }
    if (!writer.exec("COMMIT;")) {
        result->error = writer.error();
        writer.exec("ROLLBACK;");
        return false;
    }
    // After the commit: a file whose row is gone is never served, while a row
    // whose file is gone is just a miss that refetches (lookupPath checks both).
    for (const QString &file : std::as_const(files))
        QFile::remove(file);
    result->evicted += files.size();
    result->evictedBytes += bytes;
    return true;
}

} // namespace

ThumbnailDiskUsage ThumbnailCap::measure(const QString &dbPath) {
    ThumbnailDiskUsage usage;
    SqlConnection reader(dbPath, SQLITE_OPEN_READONLY);
    if (!reader.ok)
        return usage;
    SqlStatement sum(reader.db, "SELECT tier, SUM(size_bytes), COUNT(*) FROM cache_entries GROUP BY tier;");
    while (sum.next()) {
        const QString tier = sum.text(0);
        if (tier == QLatin1String("thumb")) {
            usage.thumbBytes = sum.integer(1);
            usage.thumbFiles = sum.integer(2);
        } else if (tier == QLatin1String("preview") || tier == QLatin1String("preview_source")) {
            usage.previewBytes += sum.integer(1);
            usage.previewFiles += sum.integer(2);
        } else if (tier == QLatin1String("display") || tier == QLatin1String("original")
                   || tier == QLatin1String("edited") || tier == QLatin1String("video")) {
            usage.originalsBytes += sum.integer(1);
        }
    }
    usage.ok = !sum.failed();
    return usage;
}

ThumbnailCapResult ThumbnailCap::enforce(const QString &dbPath, const QString &cacheRoot, qint64 capBytes,
                                         const std::atomic<bool> *cancel, const QSet<QString> &keep) {
    ThumbnailCapResult result;
    result.before = measure(dbPath);
    result.bytesAfter = result.before.thumbBytes;
    result.filesAfter = result.before.thumbFiles;
    if (!result.before.ok) {
        result.error = QStringLiteral("Could not read the cache index");
        return result;
    }
    if (capBytes < 0 || result.before.thumbBytes <= capBytes)
        return result;
    result.ran = true;

    // The scan runs on a read-only connection; only the writer below changes
    // anything, and only cache_entries.
    SqlConnection reader(dbPath, SQLITE_OPEN_READONLY);
    if (!reader.ok) {
        result.error = reader.error();
        return result;
    }

    // The newest capture day of the photos using each thumbnail, under both keys
    // a thumbnail can be cached by: its checksum (as edited, or else the master's) or source|asset.
    if (!reader.exec("CREATE TEMP TABLE thumb_ages(k TEXT PRIMARY KEY, day INTEGER NOT NULL) WITHOUT ROWID;")
        || !reader.exec(
            "INSERT INTO temp.thumb_ages(k, day) SELECT k, day FROM ("
            "  SELECT COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum) AS k, a.local_day AS day FROM assets a"
            "    JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id"
            "   WHERE k != ''"
            "  UNION ALL SELECT a.source_id || '|' || a.asset_id, a.local_day FROM assets a) WHERE true "
            "ON CONFLICT(k) DO UPDATE SET day = MAX(day, excluded.day);")) {
        result.error = reader.error();
        return result;
    }

    // The newest calendar year in the library is always kept.
    int protectedFromDay = INT_MAX;
    const int newest = SqlStatement(reader.db, "SELECT MAX(local_day) FROM assets WHERE is_deleted = 0;").number();
    if (newest > 0)
        protectedFromDay = (newest / 10000) * 10000 + 101;

    // Newest first, a running total says what fits; read oldest first so a pass
    // that stops early has removed the oldest. Kept rows are a newest-first
    // prefix, so reading stops at the first one.
    SqlStatement scan(reader.db,
                      "SELECT cache_key, rel_path, size_bytes, last_access_epoch_ms, day, cum FROM ("
                      "  SELECT c.cache_key, c.rel_path, c.size_bytes, c.last_access_epoch_ms,"
                      "         COALESCE(g.day, 0) AS day,"
                      "         SUM(c.size_bytes) OVER (ORDER BY COALESCE(g.day, 0) DESC, c.last_access_epoch_ms DESC,"
                      "                                 c.cache_key ROWS UNBOUNDED PRECEDING) AS cum"
                      "    FROM cache_entries c LEFT JOIN temp.thumb_ages g ON g.k = c.cache_key"
                      "   WHERE c.tier = 'thumb')"
                      " ORDER BY day ASC, last_access_epoch_ms ASC, cache_key DESC;");
    SqlConnection writer(dbPath, SQLITE_OPEN_READWRITE);
    if (!writer.ok) {
        result.error = writer.error();
        return result;
    }

    const qint64 target = qint64(double(capBytes) * kLowWatermark);
    CatalogDb previewDb(dbPath);
    if (!previewDb.openExisting(&result.error))
        return result;
    CacheManager previews(&previewDb, cacheRoot);
    QVector<Victim> batch;
    batch.reserve(kDeleteBatch);
    bool stopped = false;
    while (scan.next()) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            stopped = true;
            break;
        }
        const int day = scan.integer(4);
        const qint64 cum = scan.integer(5);
        if (cum <= target || day >= protectedFromDay) {
            result.keptSinceDay = day;
            break;
        }
        const QString relPath = scan.text(1);
        if (keep.contains(relPath))
            continue;
        batch.push_back(Victim{scan.text(0), relPath,
                               scan.integer(2), scan.integer(3), day > 0});
        if (batch.size() >= kDeleteBatch) {
            if (!removeBatch(writer, previews, cacheRoot, batch, &result)) {
                stopped = true;
                break;
            }
            batch.clear();
        }
    }
    if (scan.failed() && result.error.isEmpty())
        result.error = reader.error();
    if (!stopped && !batch.isEmpty())
        removeBatch(writer, previews, cacheRoot, batch, &result);
    result.bytesAfter = result.before.thumbBytes - result.evictedBytes;
    result.filesAfter = result.before.thumbFiles - result.evicted;
    return result;
}

} // namespace chitra
