#include "thumbnailcap.h"

#include <QDir>
#include <QFile>
#include <QVector>

#include <climits>

#include <sqlite3.h>

#include "cachemanager.h"
#include "catalogdb.h"

namespace chitra {

namespace {

constexpr int kBusyTimeoutMs = 5000;
constexpr int kDeleteBatch = 256;

struct Connection {
    sqlite3 *db = nullptr;
    ~Connection() {
        if (db)
            sqlite3_close_v2(db);
    }
    bool open(const QString &path, int flags) {
        const QByteArray p = QFile::encodeName(path);
        if (sqlite3_open_v2(p.constData(), &db, flags, nullptr) != SQLITE_OK)
            return false;
        sqlite3_busy_timeout(db, kBusyTimeoutMs);
        return true;
    }
    QString error() const { return db ? QString::fromUtf8(sqlite3_errmsg(db)) : QStringLiteral("no database"); }
    bool exec(const char *sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }
};

struct Statement {
    sqlite3_stmt *stmt = nullptr;
    Statement(sqlite3 *db, const char *sql) { sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr); }
    ~Statement() { sqlite3_finalize(stmt); }
    explicit operator bool() const { return stmt != nullptr; }
};

QString columnText(sqlite3_stmt *stmt, int col) {
    const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, col));
    return text ? QString::fromUtf8(text, sqlite3_column_bytes(stmt, col)) : QString();
}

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
bool removeBatch(Connection &writer, CacheManager &previews, const QString &cacheRoot, const QVector<Victim> &batch,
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
    Statement del(writer.db,
                  "DELETE FROM cache_entries WHERE cache_key = ?1 AND tier = 'thumb' "
                  "AND rel_path = ?2 AND last_access_epoch_ms = ?3;");
    if (!del) {
        result->error = writer.error();
        writer.exec("ROLLBACK;");
        return false;
    }
    QStringList files;
    qint64 bytes = 0;
    for (const Victim &v : batch) {
        const QString file = thumbnailFile(cacheRoot, v.relPath);
        if (file.isEmpty())
            continue;
        const QByteArray key = v.key.toUtf8();
        const QByteArray rel = v.relPath.toUtf8();
        sqlite3_reset(del.stmt);
        sqlite3_bind_text(del.stmt, 1, key.constData(), key.size(), SQLITE_TRANSIENT);
        sqlite3_bind_text(del.stmt, 2, rel.constData(), rel.size(), SQLITE_TRANSIENT);
        sqlite3_bind_int64(del.stmt, 3, v.lastAccess);
        if (sqlite3_step(del.stmt) != SQLITE_DONE) {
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
    Connection reader;
    if (!reader.open(dbPath, SQLITE_OPEN_READONLY))
        return usage;
    Statement sum(reader.db,
                  "SELECT tier, COALESCE(SUM(size_bytes), 0), COUNT(*) FROM cache_entries GROUP BY tier;");
    if (!sum)
        return usage;
    while (sqlite3_step(sum.stmt) == SQLITE_ROW) {
        const QString tier = columnText(sum.stmt, 0);
        if (tier == QLatin1String("thumb")) {
            usage.thumbBytes = sqlite3_column_int64(sum.stmt, 1);
            usage.thumbFiles = sqlite3_column_int(sum.stmt, 2);
        } else if (tier == QLatin1String("preview") || tier == QLatin1String("preview_source")) {
            usage.previewBytes += sqlite3_column_int64(sum.stmt, 1);
            usage.previewFiles += sqlite3_column_int(sum.stmt, 2);
        } else if (tier == QLatin1String("display") || tier == QLatin1String("original")
                   || tier == QLatin1String("edited") || tier == QLatin1String("video")) {
            usage.originalsBytes += sqlite3_column_int64(sum.stmt, 1);
        }
    }
    usage.ok = true;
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
    Connection reader;
    if (!reader.open(dbPath, SQLITE_OPEN_READONLY)) {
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
    {
        Statement newest(reader.db, "SELECT COALESCE(MAX(local_day), 0) FROM assets WHERE is_deleted = 0;");
        if (newest && sqlite3_step(newest.stmt) == SQLITE_ROW) {
            const int day = sqlite3_column_int(newest.stmt, 0);
            if (day > 0)
                protectedFromDay = (day / 10000) * 10000 + 101;
        }
    }

    // Newest first, a running total says what fits; read oldest first so a pass
    // that stops early has removed the oldest. Kept rows are a newest-first
    // prefix, so reading stops at the first one.
    Statement scan(reader.db,
                   "SELECT cache_key, rel_path, size_bytes, last_access_epoch_ms, day, cum FROM ("
                   "  SELECT c.cache_key, c.rel_path, c.size_bytes, c.last_access_epoch_ms,"
                   "         COALESCE(g.day, 0) AS day,"
                   "         SUM(c.size_bytes) OVER (ORDER BY COALESCE(g.day, 0) DESC, c.last_access_epoch_ms DESC,"
                   "                                 c.cache_key ROWS UNBOUNDED PRECEDING) AS cum"
                   "    FROM cache_entries c LEFT JOIN temp.thumb_ages g ON g.k = c.cache_key"
                   "   WHERE c.tier = 'thumb')"
                   " ORDER BY day ASC, last_access_epoch_ms ASC, cache_key DESC;");
    if (!scan) {
        result.error = reader.error();
        return result;
    }

    Connection writer;
    if (!writer.open(dbPath, SQLITE_OPEN_READWRITE)) {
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
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(scan.stmt)) == SQLITE_ROW) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            stopped = true;
            break;
        }
        const int day = sqlite3_column_int(scan.stmt, 4);
        const qint64 cum = sqlite3_column_int64(scan.stmt, 5);
        if (cum <= target || day >= protectedFromDay) {
            result.keptSinceDay = day;
            break;
        }
        const QString relPath = columnText(scan.stmt, 1);
        if (keep.contains(relPath))
            continue;
        batch.push_back(Victim{columnText(scan.stmt, 0), relPath,
                               sqlite3_column_int64(scan.stmt, 2), sqlite3_column_int64(scan.stmt, 3), day > 0});
        if (batch.size() >= kDeleteBatch) {
            if (!removeBatch(writer, previews, cacheRoot, batch, &result)) {
                stopped = true;
                break;
            }
            batch.clear();
        }
    }
    if (rc != SQLITE_ROW && rc != SQLITE_DONE && result.error.isEmpty())
        result.error = reader.error();
    if (!stopped && !batch.isEmpty())
        removeBatch(writer, previews, cacheRoot, batch, &result);
    result.bytesAfter = result.before.thumbBytes - result.evictedBytes;
    result.filesAfter = result.before.thumbFiles - result.evicted;
    return result;
}

} // namespace chitra
