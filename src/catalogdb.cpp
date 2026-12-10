#include "catalogdb.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#include <sqlite3.h>

namespace chitra {

namespace {

QString columnText(sqlite3_stmt *stmt, int col) {
    const unsigned char *text = sqlite3_column_text(stmt, col);
    return text ? QString::fromUtf8(reinterpret_cast<const char *>(text)) : QString();
}

// Leaves out assets of kind='local' sources (F0.7). The subquery is not correlated, so SQLite
// runs it once, and NOT IN doesn't change which index drives the scan.
QString excludeLocalSql(QLatin1String sourceIdColumn) {
    return QStringLiteral(" AND %1 NOT IN (SELECT s.source_id FROM sources s WHERE s.kind = 'local')")
        .arg(sourceIdColumn);
}

LightAsset rowToLightAsset(sqlite3_stmt *stmt) {
    LightAsset a;
    a.sourceId = columnText(stmt, 0);
    a.assetId = columnText(stmt, 1);
    a.zoneName = columnText(stmt, 2);
    a.filename = columnText(stmt, 3);
    a.captureEpochMs = sqlite3_column_int64(stmt, 4);
    a.tzOffsetSec = sqlite3_column_int(stmt, 5);
    a.localDay = sqlite3_column_int(stmt, 6);
    a.addedEpochMs = sqlite3_column_int64(stmt, 7);
    a.width = sqlite3_column_int(stmt, 8);
    a.height = sqlite3_column_int(stmt, 9);
    a.thumbChecksum = columnText(stmt, 10);
    a.editedChecksum = columnText(stmt, 11);
    a.originalChecksum = columnText(stmt, 12);
    a.localPath = columnText(stmt, 13);

    quint8 flags = FlagNone;
    if (sqlite3_column_int(stmt, 14) != 0) flags |= FlagFavorite;
    const QString itemType = columnText(stmt, 15);
    if (itemType == QLatin1String("video") || itemType == QLatin1String("movie")) flags |= FlagVideo;
    if (sqlite3_column_int(stmt, 16) != 0) flags |= FlagLivePhoto;
    if (sqlite3_column_int(stmt, 17) != 0) flags |= FlagEdited;
    if (a.zoneName.startsWith(QLatin1String("SharedSync"))) flags |= FlagShared;
    if (!a.localPath.isEmpty()) flags |= FlagLocal;
    a.flags = flags;
    return a;
}

} // namespace

CatalogDb::CatalogDb(const QString &dbPath, const QString &migrationsDir)
    : m_dbPath(dbPath),
      m_migrationsDir(migrationsDir.isEmpty() ? SchemaMigrations::defaultDirectory() : migrationsDir) {}

CatalogDb::~CatalogDb() {
    close();
}

bool CatalogDb::open(QString *errorOut) {
    QMutexLocker locker(&m_mutex);
    if (m_db)
        return true;

    const QFileInfo fi(m_dbPath);
    if (!fi.dir().exists() && !QDir().mkpath(fi.absolutePath())) {
        if (errorOut)
            *errorOut = QStringLiteral("Failed to create database directory: %1").arg(fi.absolutePath());
        return false;
    }
    QFile::setPermissions(fi.absolutePath(),
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

    const int rc = sqlite3_open_v2(
        m_dbPath.toUtf8().constData(),
        &m_db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        nullptr);
    if (rc != SQLITE_OK) {
        if (errorOut)
            *errorOut = QString::fromUtf8(m_db ? sqlite3_errmsg(m_db) : "sqlite3_open_v2 failed");
        if (m_db) {
            sqlite3_close(m_db);
            m_db = nullptr;
        }
        return false;
    }

    sqlite3_busy_timeout(m_db, 5000);

    // The UI opens the catalog before it starts chitra-sync, so it is the process
    // that normally applies pending migrations (before any other PRAGMA, so a
    // too-new database is never written to).
    QString loadErr;
    const QVector<MigrationStep> steps = SchemaMigrations::load(m_migrationsDir, &loadErr);
    if (steps.isEmpty()) {
        m_migration = MigrationOutcome();
        m_migration.error = loadErr.isEmpty() ? QStringLiteral("no migrations in %1").arg(m_migrationsDir) : loadErr;
    } else {
        m_migration = SchemaMigrations::migrate(m_db, m_dbPath, steps);
    }
    QString schemaErr;
    if (m_migration.status == MigrationOutcome::Status::TooNew) {
        schemaErr = tr("This photo library was made by a newer version of Chitra (schema %1; this version "
                       "supports up to %2). Update Chitra to open it. The library was not changed.")
                        .arg(m_migration.fromVersion)
                        .arg(m_migration.toVersion);
    } else if (m_migration.status == MigrationOutcome::Status::Failed) {
        schemaErr = tr("Could not upgrade the photo library: %1. Nothing was changed.").arg(m_migration.error);
        if (!m_migration.backupPath.isEmpty())
            schemaErr += QLatin1Char(' ') + tr("A backup is at %1.").arg(m_migration.backupPath);
    }
    if (!schemaErr.isEmpty()) {
        qWarning("catalog.db: %s", qPrintable(schemaErr));
        if (errorOut)
            *errorOut = schemaErr;
        sqlite3_close(m_db);
        m_db = nullptr;
        return false;
    }

    // WAL allows chitra-sync to write concurrently while the Qt UI reads smoothly.
    if (!execSql("PRAGMA journal_mode = WAL;", errorOut)
        || !execSql("PRAGMA synchronous = NORMAL;", errorOut)
        || !execSql("PRAGMA foreign_keys = ON;", errorOut)) {
        sqlite3_close(m_db);
        m_db = nullptr;
        return false;
    }

    return true;
}

void CatalogDb::close() {
    QMutexLocker locker(&m_mutex);
    if (m_db) {
        sqlite3_close(m_db);
        m_db = nullptr;
    }
}

bool CatalogDb::execSql(const char *sql, QString *errorOut) {
    char *errmsg = nullptr;
    const int rc = sqlite3_exec(m_db, sql, nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
        if (errorOut)
            *errorOut = QString::fromUtf8(errmsg ? errmsg : sqlite3_errmsg(m_db));
        sqlite3_free(errmsg);
        return false;
    }
    return true;
}

bool CatalogDb::upsertSource(const SourceInfo &source) {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;

    const char *sql =
        "INSERT INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms) "
        "VALUES (?1, ?2, ?3, ?4, ?5) "
        "ON CONFLICT(source_id) DO UPDATE SET "
        "kind = excluded.kind, label = excluded.label, config_json = excluded.config_json;";

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    const QByteArray id = source.sourceId.toUtf8();
    const QByteArray kind = source.kind.toUtf8();
    const QByteArray label = source.label.toUtf8();
    const QByteArray cfg = source.configJson.isEmpty() ? QByteArray("{}") : source.configJson.toUtf8();
    sqlite3_bind_text(stmt, 1, id.constData(), id.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, kind.constData(), kind.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, label.constData(), label.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, cfg.constData(), cfg.size(), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, source.lastOpenedEpochMs);

    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool CatalogDb::removeSource(const QString &sourceId) {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;
    if (!execSql("BEGIN IMMEDIATE;"))
        return false;

    const QByteArray id = sourceId.toUtf8();
    auto del = [&](const char *sql) -> bool {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_text(stmt, 1, id.constData(), id.size(), SQLITE_TRANSIENT);
        const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        return ok;
    };

    const bool ok = del("DELETE FROM assets WHERE source_id = ?1;")
        && del("DELETE FROM masters WHERE source_id = ?1;")
        && del("DELETE FROM sync_zones WHERE source_id = ?1;")
        && del("DELETE FROM sources WHERE source_id = ?1;");
    execSql(ok ? "COMMIT;" : "ROLLBACK;");
    return ok;
}

bool CatalogDb::markSourceOpened(const QString &sourceId, qint64 epochMs) {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;
    const char *sql = "UPDATE sources SET last_opened_epoch_ms = ?1 WHERE source_id = ?2;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const QByteArray id = sourceId.toUtf8();
    sqlite3_bind_int64(stmt, 1, epochMs);
    sqlite3_bind_text(stmt, 2, id.constData(), id.size(), SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

QVector<SourceInfo> CatalogDb::listSources() const {
    QMutexLocker locker(&m_mutex);
    QVector<SourceInfo> out;
    if (!m_db)
        return out;

    const char *sql =
        "SELECT s.source_id, s.kind, s.label, s.config_json, s.last_opened_epoch_ms, "
        "       (SELECT COUNT(*) FROM assets a WHERE a.source_id = s.source_id AND a.is_deleted = 0 AND a.is_hidden = 0) "
        "FROM sources s "
        "ORDER BY CASE s.kind WHEN 'icloud' THEN 0 ELSE 1 END, s.label COLLATE NOCASE;";

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return out;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        SourceInfo s;
        s.sourceId = columnText(stmt, 0);
        s.kind = columnText(stmt, 1);
        s.label = columnText(stmt, 2);
        s.configJson = columnText(stmt, 3);
        s.lastOpenedEpochMs = sqlite3_column_int64(stmt, 4);
        s.itemCount = sqlite3_column_int(stmt, 5);
        out.push_back(std::move(s));
    }
    sqlite3_finalize(stmt);
    return out;
}

QVector<LightAsset> CatalogDb::loadLightAssets(const QString &sourceFilter, bool favoritesOnly, bool includeLocal) const {
    QMutexLocker locker(&m_mutex);
    QVector<LightAsset> out;
    if (!m_db)
        return out;

    QString sql = QStringLiteral(
        "SELECT a.source_id, a.asset_id, a.zone_name, COALESCE(m.filename, ''), "
        "       a.capture_epoch_ms, a.tz_offset_sec, a.local_day, a.added_epoch_ms, "
        "       COALESCE(m.width, 0), COALESCE(m.height, 0), "
        "       COALESCE(m.thumb_checksum, ''), a.edited_checksum, COALESCE(m.original_checksum, ''), "
        "       a.local_path, a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments "
        "FROM assets a "
        "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
        "WHERE a.is_deleted = 0 AND a.is_hidden = 0");

    if (!sourceFilter.isEmpty())
        sql += QStringLiteral(" AND a.source_id = ?1");
    if (favoritesOnly)
        sql += QStringLiteral(" AND a.is_favorite = 1");
    if (!includeLocal)
        sql += excludeLocalSql(QLatin1String("a.source_id"));
    sql += QStringLiteral(" ORDER BY a.local_day DESC, a.capture_epoch_ms DESC, a.asset_id DESC;");

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sqlUtf8.constData(), sqlUtf8.size(), &stmt, nullptr) != SQLITE_OK)
        return out;

    const QByteArray srcUtf8 = sourceFilter.toUtf8();
    if (!sourceFilter.isEmpty())
        sqlite3_bind_text(stmt, 1, srcUtf8.constData(), srcUtf8.size(), SQLITE_TRANSIENT);

    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.push_back(rowToLightAsset(stmt));

    sqlite3_finalize(stmt);
    return out;
}

bool CatalogDb::beginRead() {
    QMutexLocker locker(&m_mutex);
    return m_db && sqlite3_exec(m_db, "BEGIN;", nullptr, nullptr, nullptr) == SQLITE_OK;
}

void CatalogDb::endRead() {
    QMutexLocker locker(&m_mutex);
    if (m_db && !sqlite3_get_autocommit(m_db))
        sqlite3_exec(m_db, "COMMIT;", nullptr, nullptr, nullptr);
}

QVector<QPair<int, int>> CatalogDb::loadDayCounts(const CatalogFilter &filter) const {
    QMutexLocker locker(&m_mutex);
    QVector<QPair<int, int>> out;
    if (!m_db)
        return out;
    QString sql = QStringLiteral("SELECT local_day, COUNT(*) FROM assets WHERE is_deleted = 0 AND is_hidden = 0");
    if (!filter.sourceId.isEmpty())
        sql += QStringLiteral(" AND source_id = ?1");
    if (filter.favoritesOnly)
        sql += QStringLiteral(" AND is_favorite = 1");
    if (!filter.includeLocal)
        sql += excludeLocalSql(QLatin1String("assets.source_id"));
    sql += QStringLiteral(" GROUP BY local_day ORDER BY local_day DESC;");

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sqlUtf8.constData(), int(sqlUtf8.size()), &stmt, nullptr) != SQLITE_OK)
        return out;
    const QByteArray srcUtf8 = filter.sourceId.toUtf8();
    if (!filter.sourceId.isEmpty())
        sqlite3_bind_text(stmt, 1, srcUtf8.constData(), int(srcUtf8.size()), SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.push_back({sqlite3_column_int(stmt, 0), sqlite3_column_int(stmt, 1)});
    sqlite3_finalize(stmt);
    return out;
}

qint64 CatalogDb::maxAssetRowid() const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return 0;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT COALESCE(MAX(rowid), 0) FROM assets;", -1, &stmt, nullptr) != SQLITE_OK)
        return 0;
    qint64 out = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        out = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return out;
}

bool CatalogDb::streamGridAssets(const CatalogFilter &filter, qint64 afterRowid,
                                 const std::function<bool(GridAsset &&)> &sink) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;

    // Text columns first, in GridAsset::Field order, so they pack straight into one buffer.
    QString sql = QStringLiteral(
        "SELECT a.source_id, a.asset_id, COALESCE(m.filename, ''), COALESCE(m.thumb_checksum, ''), "
        "       a.edited_checksum, COALESCE(m.original_checksum, ''), a.local_path, "
        "       a.capture_epoch_ms, a.added_epoch_ms, a.local_day, COALESCE(m.width, 0), COALESCE(m.height, 0), "
        "       a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments, a.zone_name "
        "FROM assets a "
        "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id ");
    // A delta read walks the rowid range; the unary + keeps SQLite from scanning the
    // whole (is_deleted, is_hidden, ...) index instead.
    if (afterRowid >= 0)
        sql += QStringLiteral("WHERE a.rowid > ?2 AND +a.is_deleted = 0 AND +a.is_hidden = 0");
    else
        sql += QStringLiteral("WHERE a.is_deleted = 0 AND a.is_hidden = 0");
    if (!filter.sourceId.isEmpty())
        sql += QStringLiteral(" AND a.source_id = ?1");
    if (filter.favoritesOnly)
        sql += QStringLiteral(" AND a.is_favorite = 1");
    if (!filter.includeLocal)
        sql += excludeLocalSql(QLatin1String("a.source_id"));
    sql += QStringLiteral(" ORDER BY a.local_day DESC, a.capture_epoch_ms DESC, a.asset_id DESC;");

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sqlUtf8.constData(), int(sqlUtf8.size()), &stmt, nullptr) != SQLITE_OK)
        return false;
    const QByteArray srcUtf8 = filter.sourceId.toUtf8();
    if (!filter.sourceId.isEmpty())
        sqlite3_bind_text(stmt, 1, srcUtf8.constData(), int(srcUtf8.size()), SQLITE_TRANSIENT);
    if (afterRowid >= 0)
        sqlite3_bind_int64(stmt, 2, afterRowid);

    auto text = [stmt](int col) {
        const char *p = reinterpret_cast<const char *>(sqlite3_column_text(stmt, col));
        return p ? std::string_view(p, size_t(sqlite3_column_bytes(stmt, col))) : std::string_view();
    };
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        GridAsset g;
        const std::string_view localPath = text(6);
        g.text = GridAsset::packText(text(0), text(1), text(2), text(3), text(4), text(5), localPath);
        g.captureEpochMs = sqlite3_column_int64(stmt, 7);
        g.addedEpochMs = sqlite3_column_int64(stmt, 8);
        g.localDay = sqlite3_column_int(stmt, 9);
        g.width = sqlite3_column_int(stmt, 10);
        g.height = sqlite3_column_int(stmt, 11);
        // Same flag rules as rowToLightAsset.
        quint8 flags = FlagNone;
        if (sqlite3_column_int(stmt, 12) != 0) flags |= FlagFavorite;
        const std::string_view itemType = text(13);
        if (itemType == "video" || itemType == "movie") flags |= FlagVideo;
        if (sqlite3_column_int(stmt, 14) != 0) flags |= FlagLivePhoto;
        if (sqlite3_column_int(stmt, 15) != 0) flags |= FlagEdited;
        if (text(16).substr(0, 10) == "SharedSync") flags |= FlagShared;
        if (!localPath.empty()) flags |= FlagLocal;
        g.flags = flags;
        if (!sink(std::move(g))) {
            rc = SQLITE_DONE;
            break;
        }
    }
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

std::optional<LightAsset> CatalogDb::getAsset(const QString &sourceId, const QString &assetId) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return std::nullopt;

    const char *sql =
        "SELECT a.source_id, a.asset_id, a.zone_name, COALESCE(m.filename, ''), "
        "       a.capture_epoch_ms, a.tz_offset_sec, a.local_day, a.added_epoch_ms, "
        "       COALESCE(m.width, 0), COALESCE(m.height, 0), "
        "       COALESCE(m.thumb_checksum, ''), a.edited_checksum, COALESCE(m.original_checksum, ''), "
        "       a.local_path, a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments "
        "FROM assets a "
        "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
        "WHERE a.source_id = ?1 AND a.asset_id = ?2 LIMIT 1;";

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return std::nullopt;

    const QByteArray s = sourceId.toUtf8();
    const QByteArray a = assetId.toUtf8();
    sqlite3_bind_text(stmt, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, a.constData(), a.size(), SQLITE_TRANSIENT);

    std::optional<LightAsset> result;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        result = rowToLightAsset(stmt);
    sqlite3_finalize(stmt);
    return result;
}

int CatalogDb::countAssets(const QString &sourceFilter, bool favoritesOnly, bool includeLocal) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return 0;

    QString sql = QStringLiteral("SELECT COUNT(*) FROM assets WHERE is_deleted = 0 AND is_hidden = 0");
    if (!sourceFilter.isEmpty())
        sql += QStringLiteral(" AND source_id = ?1");
    if (favoritesOnly)
        sql += QStringLiteral(" AND is_favorite = 1");
    if (!includeLocal)
        sql += excludeLocalSql(QLatin1String("assets.source_id"));
    sql += QLatin1Char(';');

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sqlUtf8.constData(), sqlUtf8.size(), &stmt, nullptr) != SQLITE_OK)
        return 0;

    const QByteArray srcUtf8 = sourceFilter.toUtf8();
    if (!sourceFilter.isEmpty())
        sqlite3_bind_text(stmt, 1, srcUtf8.constData(), srcUtf8.size(), SQLITE_TRANSIENT);

    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return count;
}

int CatalogDb::countNewSince(const QString &sourceFilter, qint64 sinceEpochMs, bool includeLocal) const {
    if (sinceEpochMs <= 0)
        return 0;
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return 0;

    QString sql = QStringLiteral(
        "SELECT COUNT(*) FROM assets WHERE is_deleted = 0 AND is_hidden = 0 AND added_epoch_ms > ?1");
    if (!sourceFilter.isEmpty())
        sql += QStringLiteral(" AND source_id = ?2");
    if (!includeLocal)
        sql += excludeLocalSql(QLatin1String("assets.source_id"));
    sql += QLatin1Char(';');

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sqlUtf8.constData(), sqlUtf8.size(), &stmt, nullptr) != SQLITE_OK)
        return 0;

    sqlite3_bind_int64(stmt, 1, sinceEpochMs);
    const QByteArray srcUtf8 = sourceFilter.toUtf8();
    if (!sourceFilter.isEmpty())
        sqlite3_bind_text(stmt, 2, srcUtf8.constData(), srcUtf8.size(), SQLITE_TRANSIENT);

    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return count;
}

bool CatalogDb::syncLocalAssets(const QString &sourceId, const QVector<LightAsset> &assets) {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;
    if (!execSql("BEGIN IMMEDIATE;"))
        return false;

    const QByteArray srcUtf8 = sourceId.toUtf8();

    // Mark existing local assets as deleted first; active ones will be unmarked below.
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE assets SET is_deleted = 1 WHERE source_id = ?1;", -1, &stmt, nullptr) != SQLITE_OK) {
            execSql("ROLLBACK;");
            return false;
        }
        sqlite3_bind_text(stmt, 1, srcUtf8.constData(), srcUtf8.size(), SQLITE_TRANSIENT);
        const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        if (!ok) {
            execSql("ROLLBACK;");
            return false;
        }
    }

    const char *masterSql =
        "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum, thumb_checksum, is_deleted) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 0) "
        "ON CONFLICT(source_id, master_id) DO UPDATE SET "
        "filename = excluded.filename, item_type = excluded.item_type, width = excluded.width, height = excluded.height, "
        "original_checksum = excluded.original_checksum, thumb_checksum = excluded.thumb_checksum, is_deleted = 0;";

    const char *assetSql =
        "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, tz_offset_sec, local_day, "
        "                    added_epoch_ms, is_favorite, is_hidden, is_deleted, is_live_photo, has_adjustments, local_path) "
        "VALUES (?1, ?2, 'local', ?2, ?3, ?4, ?5, ?6, ?7, 0, 0, 0, 0, ?8) "
        "ON CONFLICT(source_id, asset_id) DO UPDATE SET "
        "capture_epoch_ms = excluded.capture_epoch_ms, tz_offset_sec = excluded.tz_offset_sec, local_day = excluded.local_day, "
        "is_deleted = 0, local_path = excluded.local_path;";

    sqlite3_stmt *mStmt = nullptr;
    sqlite3_stmt *aStmt = nullptr;
    if (sqlite3_prepare_v2(m_db, masterSql, -1, &mStmt, nullptr) != SQLITE_OK
        || sqlite3_prepare_v2(m_db, assetSql, -1, &aStmt, nullptr) != SQLITE_OK) {
        sqlite3_finalize(mStmt);
        sqlite3_finalize(aStmt);
        execSql("ROLLBACK;");
        return false;
    }

    bool ok = true;
    for (const LightAsset &item : assets) {
        const QByteArray aid = item.assetId.toUtf8();
        const QByteArray fname = item.filename.toUtf8();
        const QByteArray itype = item.isVideo() ? QByteArray("video") : QByteArray("image");
        const QByteArray origCs = item.originalChecksum.toUtf8();
        const QByteArray thumbCs = item.thumbChecksum.toUtf8();
        const QByteArray path = item.localPath.toUtf8();

        sqlite3_reset(mStmt);
        sqlite3_bind_text(mStmt, 1, srcUtf8.constData(), srcUtf8.size(), SQLITE_TRANSIENT);
        sqlite3_bind_text(mStmt, 2, aid.constData(), aid.size(), SQLITE_TRANSIENT);
        sqlite3_bind_text(mStmt, 3, fname.constData(), fname.size(), SQLITE_TRANSIENT);
        sqlite3_bind_text(mStmt, 4, itype.constData(), itype.size(), SQLITE_TRANSIENT);
        sqlite3_bind_int(mStmt, 5, item.width);
        sqlite3_bind_int(mStmt, 6, item.height);
        sqlite3_bind_text(mStmt, 7, origCs.constData(), origCs.size(), SQLITE_TRANSIENT);
        sqlite3_bind_text(mStmt, 8, thumbCs.constData(), thumbCs.size(), SQLITE_TRANSIENT);
        if (sqlite3_step(mStmt) != SQLITE_DONE) {
            ok = false;
            break;
        }

        sqlite3_reset(aStmt);
        sqlite3_bind_text(aStmt, 1, srcUtf8.constData(), srcUtf8.size(), SQLITE_TRANSIENT);
        sqlite3_bind_text(aStmt, 2, aid.constData(), aid.size(), SQLITE_TRANSIENT);
        sqlite3_bind_int64(aStmt, 3, item.captureEpochMs);
        sqlite3_bind_int(aStmt, 4, item.tzOffsetSec);
        sqlite3_bind_int(aStmt, 5, item.localDay);
        sqlite3_bind_int64(aStmt, 6, item.addedEpochMs);
        sqlite3_bind_int(aStmt, 7, item.isFavorite() ? 1 : 0);
        sqlite3_bind_text(aStmt, 8, path.constData(), path.size(), SQLITE_TRANSIENT);
        if (sqlite3_step(aStmt) != SQLITE_DONE) {
            ok = false;
            break;
        }
    }

    sqlite3_finalize(mStmt);
    sqlite3_finalize(aStmt);

    if (ok) {
        sqlite3_stmt *clean = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM assets WHERE source_id = ?1 AND is_deleted = 1;", -1, &clean, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(clean, 1, srcUtf8.constData(), srcUtf8.size(), SQLITE_TRANSIENT);
            ok = (sqlite3_step(clean) == SQLITE_DONE);
            sqlite3_finalize(clean);
        } else {
            ok = false;
        }
    }

    if (ok) {
        const char *pruneMastersSql =
            "DELETE FROM masters "
            "WHERE source_id = ?1 "
            "  AND NOT EXISTS ("
            "      SELECT 1 FROM assets a "
            "      WHERE a.source_id = masters.source_id "
            "        AND a.master_id = masters.master_id "
            "        AND a.is_deleted = 0"
            "  );";
        sqlite3_stmt *prune = nullptr;
        if (sqlite3_prepare_v2(m_db, pruneMastersSql, -1, &prune, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(prune, 1, srcUtf8.constData(), srcUtf8.size(), SQLITE_TRANSIENT);
            ok = (sqlite3_step(prune) == SQLITE_DONE);
            sqlite3_finalize(prune);
        } else {
            ok = false;
        }
    }

    execSql(ok ? "COMMIT;" : "ROLLBACK;");
    return ok;
}

bool CatalogDb::recordCacheEntry(const QString &cacheKey, CacheTier tier,
                                 const QString &relPath, qint64 sizeBytes, qint64 nowEpochMs) {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;
    const char *sql =
        "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
        "VALUES (?1, ?2, ?3, ?4, ?5) "
        "ON CONFLICT(cache_key, tier) DO UPDATE SET "
        "rel_path = excluded.rel_path, size_bytes = excluded.size_bytes, last_access_epoch_ms = excluded.last_access_epoch_ms;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    const QByteArray k = cacheKey.toUtf8();
    const QByteArray t = cacheTierName(tier).toUtf8();
    const QByteArray p = relPath.toUtf8();
    sqlite3_bind_text(stmt, 1, k.constData(), k.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, t.constData(), t.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, p.constData(), p.size(), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, sizeBytes);
    sqlite3_bind_int64(stmt, 5, nowEpochMs);

    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

QString CatalogDb::lookupCacheRelPath(const QString &cacheKey, CacheTier tier) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return {};
    const char *sql = "SELECT rel_path FROM cache_entries WHERE cache_key = ?1 AND tier = ?2 LIMIT 1;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return {};

    const QByteArray k = cacheKey.toUtf8();
    const QByteArray t = cacheTierName(tier).toUtf8();
    sqlite3_bind_text(stmt, 1, k.constData(), k.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, t.constData(), t.size(), SQLITE_TRANSIENT);

    QString rel;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        rel = columnText(stmt, 0);
    sqlite3_finalize(stmt);
    return rel;
}

bool CatalogDb::hasCacheEntry(const QString &cacheKey, CacheTier tier) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;
    const char *sql = "SELECT 1 FROM cache_entries WHERE cache_key = ?1 AND tier = ?2 LIMIT 1;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    const QByteArray k = cacheKey.toUtf8();
    const QByteArray t = cacheTierName(tier).toUtf8();
    sqlite3_bind_text(stmt, 1, k.constData(), k.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, t.constData(), t.size(), SQLITE_TRANSIENT);

    const bool exists = (sqlite3_step(stmt) == SQLITE_ROW);
    sqlite3_finalize(stmt);
    return exists;
}

bool CatalogDb::touchCacheEntry(const QString &cacheKey, CacheTier tier, qint64 nowEpochMs) {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;
    const char *sql = "UPDATE cache_entries SET last_access_epoch_ms = ?1 WHERE cache_key = ?2 AND tier = ?3;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;

    const QByteArray k = cacheKey.toUtf8();
    const QByteArray t = cacheTierName(tier).toUtf8();
    sqlite3_bind_int64(stmt, 1, nowEpochMs);
    sqlite3_bind_text(stmt, 2, k.constData(), k.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, t.constData(), t.size(), SQLITE_TRANSIENT);

    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

qint64 CatalogDb::tierTotalBytes(CacheTier tier) const {
    return tierTotalBytes(QVector<CacheTier>{tier});
}

qint64 CatalogDb::tierTotalBytes(const QVector<CacheTier> &tiers) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db || tiers.isEmpty())
        return 0;

    QStringList placeholders;
    for (int i = 0; i < tiers.size(); ++i)
        placeholders << QStringLiteral("?%1").arg(i + 1);
    const QByteArray sql =
        QStringLiteral("SELECT COALESCE(SUM(size_bytes), 0) FROM cache_entries WHERE tier IN (%1);")
            .arg(placeholders.join(QLatin1Char(',')))
            .toUtf8();

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.constData(), sql.size(), &stmt, nullptr) != SQLITE_OK)
        return 0;

    QVector<QByteArray> names;
    names.reserve(tiers.size());
    for (int i = 0; i < tiers.size(); ++i) {
        names.push_back(cacheTierName(tiers[i]).toUtf8());
        sqlite3_bind_text(stmt, i + 1, names.back().constData(), names.back().size(), SQLITE_TRANSIENT);
    }

    qint64 total = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        total = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return total;
}

QStringList CatalogDb::evictTiersOverBudget(const QVector<CacheTier> &tiers, qint64 budgetBytes,
                                            const QString &excludeKey,
                                            std::optional<CacheTier> excludeTier) {
    QMutexLocker locker(&m_mutex);
    QStringList evicted;
    if (!m_db || tiers.isEmpty() || budgetBytes < 0)
        return evicted;

    QStringList placeholders;
    for (int i = 0; i < tiers.size(); ++i)
        placeholders << QStringLiteral("?%1").arg(i + 1);
    const QString inClause = placeholders.join(QLatin1Char(','));

    QVector<QByteArray> names;
    names.reserve(tiers.size());
    for (CacheTier t : tiers)
        names.push_back(cacheTierName(t).toUtf8());

    if (!execSql("BEGIN IMMEDIATE;"))
        return evicted;

    qint64 total = 0;
    {
        const QByteArray sumSql =
            QStringLiteral("SELECT COALESCE(SUM(size_bytes), 0) FROM cache_entries WHERE tier IN (%1);")
                .arg(inClause)
                .toUtf8();
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sumSql.constData(), sumSql.size(), &stmt, nullptr) == SQLITE_OK) {
            for (int i = 0; i < names.size(); ++i)
                sqlite3_bind_text(stmt, i + 1, names[i].constData(), names[i].size(), SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_ROW)
                total = sqlite3_column_int64(stmt, 0);
            sqlite3_finalize(stmt);
        }
    }

    if (total <= budgetBytes) {
        execSql("COMMIT;");
        return evicted;
    }

    struct Victim {
        QString key;
        QString tier;
        QString relPath;
        qint64 size;
    };
    QVector<Victim> victims;

    const QString excludeTierName = excludeTier.has_value() ? cacheTierName(*excludeTier) : QString();

    {
        const QByteArray selSql =
            QStringLiteral("SELECT cache_key, tier, rel_path, size_bytes FROM cache_entries "
                           "WHERE tier IN (%1) ORDER BY last_access_epoch_ms ASC, cache_key ASC;")
                .arg(inClause)
                .toUtf8();
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, selSql.constData(), selSql.size(), &stmt, nullptr) == SQLITE_OK) {
            for (int i = 0; i < names.size(); ++i)
                sqlite3_bind_text(stmt, i + 1, names[i].constData(), names[i].size(), SQLITE_TRANSIENT);
            while (total > budgetBytes && sqlite3_step(stmt) == SQLITE_ROW) {
                Victim v;
                v.key = columnText(stmt, 0);
                v.tier = columnText(stmt, 1);
                v.relPath = columnText(stmt, 2);
                v.size = sqlite3_column_int64(stmt, 3);
                if (!excludeKey.isEmpty() && v.key == excludeKey
                    && (!excludeTier.has_value() || v.tier == excludeTierName)) {
                    continue;
                }
                total -= v.size;
                victims.push_back(std::move(v));
            }
            sqlite3_finalize(stmt);
        }
    }

    sqlite3_stmt *delStmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM cache_entries WHERE cache_key = ?1 AND tier = ?2;", -1, &delStmt, nullptr) == SQLITE_OK) {
        for (const Victim &v : victims) {
            const QByteArray k = v.key.toUtf8();
            const QByteArray t = v.tier.toUtf8();
            sqlite3_reset(delStmt);
            sqlite3_bind_text(delStmt, 1, k.constData(), k.size(), SQLITE_TRANSIENT);
            sqlite3_bind_text(delStmt, 2, t.constData(), t.size(), SQLITE_TRANSIENT);
            if (sqlite3_step(delStmt) == SQLITE_DONE)
                evicted << v.relPath;
        }
        sqlite3_finalize(delStmt);
    }

    execSql("COMMIT;");
    return evicted;
}

QStringList CatalogDb::clearTiers(const QVector<CacheTier> &tiers) {
    QMutexLocker locker(&m_mutex);
    QStringList removed;
    if (!m_db || tiers.isEmpty())
        return removed;

    QStringList placeholders;
    placeholders.reserve(tiers.size());
    QVector<QByteArray> names;
    names.reserve(tiers.size());
    for (int i = 0; i < tiers.size(); ++i) {
        placeholders << QStringLiteral("?%1").arg(i + 1);
        names.push_back(cacheTierName(tiers[i]).toUtf8());
    }
    const QString inClause = placeholders.join(QLatin1Char(','));

    if (!execSql("BEGIN IMMEDIATE;"))
        return removed;

    {
        const QByteArray selSql =
            QStringLiteral("SELECT rel_path FROM cache_entries WHERE tier IN (%1);")
                .arg(inClause)
                .toUtf8();
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, selSql.constData(), selSql.size(), &stmt, nullptr) != SQLITE_OK) {
            execSql("ROLLBACK;");
            return {};
        }
        for (int i = 0; i < names.size(); ++i)
            sqlite3_bind_text(stmt, i + 1, names[i].constData(), names[i].size(), SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW)
            removed << columnText(stmt, 0);
        sqlite3_finalize(stmt);
    }

    bool ok = false;
    {
        const QByteArray delSql =
            QStringLiteral("DELETE FROM cache_entries WHERE tier IN (%1);")
                .arg(inClause)
                .toUtf8();
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, delSql.constData(), delSql.size(), &stmt, nullptr) == SQLITE_OK) {
            for (int i = 0; i < names.size(); ++i)
                sqlite3_bind_text(stmt, i + 1, names[i].constData(), names[i].size(), SQLITE_TRANSIENT);
            ok = (sqlite3_step(stmt) == SQLITE_DONE);
            sqlite3_finalize(stmt);
        }
    }

    if (!ok) {
        execSql("ROLLBACK;");
        return {};
    }

    execSql("COMMIT;");
    return removed;
}

} // namespace chitra
