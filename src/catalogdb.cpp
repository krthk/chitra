#include "catalogdb.h"

#include "heropicker.h"
#include "indexafterclose.h"
#include "processlock.h"
#include "singleinstance.h"
#include "sqlstatement.h"
#include "syncserver.h"

#include <QDBusConnection>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#include <sqlite3.h>

#include <utility>

namespace chitra {

// Holds asset rows to one library; prefix is the assets table alias ("a." or empty). The
// Shared Library's zone is SharedSync-<uuid>, and anything else (the personal zone, files
// waiting to upload to it) is personal. The range is idx_assets_shared_library's own.
QString librarySql(Library library, QLatin1String prefix) {
    if (library == Library::Both)
        return QString();
    return QStringLiteral(" AND %2(%1zone_name >= 'SharedSync' AND %1zone_name < 'SharedSynd')")
        .arg(prefix, library == Library::Personal ? QStringLiteral("NOT ") : QString());
}

// The view's own conditions on assets (Favorites, a media type, Recently Added, Edited);
// prefix is the assets table alias ("a." or empty). Values are integers, so inlined.
QString viewFilterSql(const CatalogFilter &filter, QLatin1String prefix) {
    QString sql;
    if (filter.favoritesOnly)
        sql += QStringLiteral(" AND %1is_favorite = 1").arg(prefix);
    if (filter.mediaKinds != 0)
        sql += QStringLiteral(" AND (%1media_kinds & %2) != 0").arg(prefix).arg(filter.mediaKinds);
    if (filter.addedSinceMs > 0)
        sql += QStringLiteral(" AND %1added_epoch_ms >= %2").arg(prefix).arg(filter.addedSinceMs);
    if (filter.editedOnly)
        sql += QStringLiteral(" AND %1has_adjustments != 0").arg(prefix);
    if (filter.firstDay > 0)
        sql += QStringLiteral(" AND %1local_day >= %2").arg(prefix).arg(filter.firstDay);
    if (filter.lastDay > 0)
        sql += QStringLiteral(" AND %1local_day > 0 AND %1local_day <= %2").arg(prefix).arg(filter.lastDay); // 0: no date
    if (filter.heldDeletionsOnly)
        sql += QStringLiteral(" AND (%1source_id, %1asset_id) IN "
                              "(SELECT source_id, asset_id FROM pending_deletions WHERE held = 1)").arg(prefix);
    return sql;
}

namespace {

// A statement whose failure readFailed() is to tell.
class Read : public SqlStatement {
public:
    template <typename Sql>
    Read(sqlite3 *db, const Sql &sql, bool &anyFailed) : SqlStatement(db, sql), m_anyFailed(anyFailed) {}
    ~Read() { m_anyFailed |= failed(); }
    void again() {
        m_anyFailed |= failed();
        SqlStatement::again();
    }

private:
    bool &m_anyFailed;
};

// The sources a library view leaves out: Shared Albums.
constexpr QLatin1String kSharedSources("SELECT s.source_id FROM sources s WHERE s.kind = 'icloud_shared'");

// Holds rows to one source (?1), or without one leaves out assets of kind='icloud_shared' row by
// row (only when such a source exists). For statements that read every row anyway, or whose index
// holds source_id; library counts use libraryCountSql instead.
QString sourceSql(const QString &source, QLatin1String sourceIdColumn, bool hasSharedAlbums) {
    if (!source.isEmpty())
        return QStringLiteral(" AND %1 = ?1").arg(sourceIdColumn);
    return hasSharedAlbums ? QStringLiteral(" AND %1 NOT IN (%2)").arg(sourceIdColumn, kSharedSources) : QString();
}

// COUNT(*) of the library's visible assets matching `where`, grouped by `key` unless it is
// empty. Testing each row's source_id would look up every row in the table, as the
// counting indexes have no source_id (#51), so with Shared Albums present this counts
// every row from the index and subtracts the Shared Albums' rows, which
// idx_assets_source_sort finds directly. One statement, so both read the same snapshot.
// The Shared Library's photos are all in idx_assets_shared_library, so its counts read
// only that, and the Personal Library's are everything's minus those (#22).
QString libraryCountSql(const QString &key, const QString &indexHint, const QString &where, bool hasSharedAlbums,
                        Library library) {
    const QString cols = key.isEmpty() ? QString() : key + QStringLiteral(", ");
    const QString group = key.isEmpty() ? QString() : QStringLiteral(" GROUP BY ") + key;
    const auto sharedLibrary = [&](const char *count) {
        return QStringLiteral("SELECT %1%2 AS n FROM assets INDEXED BY idx_assets_shared_library WHERE %3%4%5")
            .arg(cols, QLatin1String(count), where, librarySql(Library::Shared, QLatin1String("")), group);
    };
    if (library == Library::Shared)
        return sharedLibrary("COUNT(*)");
    const QString all = QStringLiteral("SELECT %1COUNT(*) AS n FROM assets%2 WHERE %3%4").arg(cols, indexHint, where, group);
    QStringList parts{all};
    if (hasSharedAlbums)
        parts << QStringLiteral("SELECT %1-COUNT(*) FROM assets INDEXED BY idx_assets_source_sort "
                                "WHERE source_id IN (%2) AND %3%4")
                     .arg(cols, kSharedSources, where, group);
    if (library == Library::Personal)
        parts << sharedLibrary("-COUNT(*)");
    if (parts.size() == 1)
        return all;
    if (key.isEmpty())
        return QStringLiteral("SELECT (%1)").arg(parts.join(QLatin1String(") + (")));
    return QStringLiteral("SELECT %1, SUM(n) FROM (%2) GROUP BY %1 HAVING SUM(n) > 0")
        .arg(key, parts.join(QLatin1String(" UNION ALL ")));
}

// Which rows a view is made of: live photos that aren't hidden, or (Recently Deleted) the
// deleted ones iCloud still holds. Hidden photos (is_hidden 1) stay out of both: no view shows them yet. Frames
// folded under their burst's top photo (2) are in some. Bursts has the top photos alone, and those of a burst that no
// sync has read yet, which have no burst_id. prefix is the assets table alias ("a." or empty).
QString visibleSql(const CatalogFilter &filter, QLatin1String prefix) {
    return (filter.deletedOnly ? QStringLiteral("%1in_recently_deleted != 0 AND %1is_deleted = 1 AND ").arg(prefix)
                               : QStringLiteral("%1is_deleted = 0 AND ").arg(prefix))
        + (filter.showsFolded() ? QStringLiteral("%1is_hidden != 1") : QStringLiteral("%1is_hidden = 0")).arg(prefix)
        + (filter.isBursts() ? QStringLiteral(" AND (%1burst_top != 0 OR %1burst_id = '')").arg(prefix) : QString());
}

// The rows of a view that its counts read. Those of Bursts take away the frames beside the top photos (otherFramesSql),
// as the indexes of visible photos that libraryCountSql() counts from don't tell them apart.
QString countedSql(const CatalogFilter &filter) {
    return (filter.isBursts() ? QStringLiteral("is_deleted = 0 AND is_hidden = 0") : visibleSql(filter, QLatin1String("")))
        + viewFilterSql(filter, QLatin1String(""));
}

// What is selected from the frames that have a tile beside their burst's top photo, but none in Bursts. The source is ?1.
QString otherFramesSql(const QString &columns, const CatalogFilter &bursts, bool hasSharedAlbums) {
    return QStringLiteral("SELECT %1 FROM assets INDEXED BY idx_assets_burst WHERE burst_id != '' AND burst_top = 0 AND ").arg(columns)
        + countedSql(bursts) + sourceSql(bursts.sourceId, QLatin1String("source_id"), hasSharedAlbums)
        + librarySql(bursts.viewLibrary(), QLatin1String(""));
}

// How long a statement waits for chitra-sync's write lock. Reads never wait (WAL); a
// write on this connection holds m_mutex while it waits, and with it every thumbnail
// lookup and GUI-thread read, so writes that can be skipped or retried wait less.
constexpr int kBusyTimeoutMs = 5000;

class BusyTimeoutScope {
public:
    BusyTimeoutScope(sqlite3 *db, int ms) : m_db(db) { sqlite3_busy_timeout(m_db, ms); }
    ~BusyTimeoutScope() { sqlite3_busy_timeout(m_db, kBusyTimeoutMs); }
    BusyTimeoutScope(const BusyTimeoutScope &) = delete;
    BusyTimeoutScope &operator=(const BusyTimeoutScope &) = delete;

private:
    sqlite3 *m_db;
};

// A photo's AssetFlags. Four columns from `first` hold is_favorite, the master's item_type, is_live_photo and has_adjustments.
quint8 assetFlags(const SqlStatement &row, int first, int zoneName) {
    quint8 flags = FlagNone;
    if (row.integer(first) != 0) flags |= FlagFavorite;
    if (row.bytes(first + 1) == "video") flags |= FlagVideo;
    if (row.integer(first + 2) != 0) flags |= FlagLivePhoto;
    if (row.integer(first + 3) != 0) flags |= FlagEdited;
    if (row.bytes(zoneName).substr(0, 10) == "SharedSync") flags |= FlagShared;
    return flags;
}

// What rowToLightAsset() reads.
#define CHITRA_LIGHT_ASSETS \
    "SELECT a.source_id, a.asset_id, a.zone_name, COALESCE(m.filename, ''), " \
    "       a.capture_epoch_ms, a.tz_offset_sec, a.local_day, a.added_epoch_ms, " \
    "       COALESCE(m.width, 0), COALESCE(m.height, 0), " \
    "       COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum, ''), a.edited_checksum, COALESCE(m.original_checksum, ''), " \
    "       a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments, " \
    "       a.duration_ms " \
    "FROM assets a " \
    "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "

LightAsset rowToLightAsset(const SqlStatement &row) {
    LightAsset a;
    a.sourceId = row.text(0);
    a.assetId = row.text(1);
    a.zoneName = row.text(2);
    a.filename = row.text(3);
    a.captureEpochMs = row.integer(4);
    a.tzOffsetSec = row.integer(5);
    a.localDay = row.integer(6);
    a.addedEpochMs = row.integer(7);
    a.width = row.integer(8);
    a.height = row.integer(9);
    a.thumbChecksum = row.text(10);
    a.editedChecksum = row.text(11);
    a.originalChecksum = row.text(12);
    a.flags = assetFlags(row, 13, 2);
    if (a.flags & FlagVideo)
        a.durationSec = durationSecFromMs(row.integer(17));
    return a;
}

QString tierIn(const QVector<CacheTier> &tiers) {
    QStringList names;
    for (const CacheTier tier : tiers)
        names << QLatin1Char('\'') + cacheTierName(tier) + QLatin1Char('\'');
    return QStringLiteral("tier IN (%1)").arg(names.join(QLatin1Char(',')));
}

} // namespace

QString whatElseUsesTheLibrary(const QString &dataDir) {
    const auto busy = [](const char *what, const char *then) {
        return QStringLiteral("%1 from before the update is at work on the photo library, so this can't upgrade it. "
                              "Nothing was changed; it works once %2.")
            .arg(QLatin1String(what), QLatin1String(then));
    };
    // The window of this login's library, which is the one commands use: SingleInstance names it after that.
    // Without a session bus a window runs without its name, so there may be one nobody can see.
    if (!QDBusConnection::sessionBus().isConnected())
        return QStringLiteral("Without a session bus, this can't tell whether a Chitra window from before the update "
                              "has the photo library open, so it can't upgrade it. Nothing was changed; it works once "
                              "you have opened and closed the Chitra window.");
    // Also one on another session bus, which only the library's server knows of (#729).
    if (SingleInstance::isRunning()
        || syncserver::report(dataDir).value_or(QJsonObject()).value(QStringLiteral("app")).toBool())
        return busy("A Chitra window", "you have quit Chitra and opened it again");
    // Also `chitra index` run by hand, whose worker holds index.lock while it builds.
    if (indexafterclose::report(dataDir) || flockHeld(QFile::encodeName(QDir(dataDir).filePath(QStringLiteral("index.lock"))).constData()))
        return busy("Getting search ready", "that has finished, or once you have opened and closed the Chitra window");
    if (syncserver::isAtWork(dataDir))
        return busy("chitra-sync", "that has finished, or once you have opened and closed the Chitra window");
    return QString();
}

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
        return closeFailedLocked(QString::fromUtf8(m_db ? sqlite3_errmsg(m_db) : "sqlite3_open_v2 failed"), errorOut);
    }

    sqlite3_busy_timeout(m_db, kBusyTimeoutMs);

    // The UI opens the catalog before it starts chitra-sync, so it is the process that
    // normally applies pending migrations; a command does when nothing else uses the library
    // (openForReading). Before any other PRAGMA, so a too-new database is never written to.
    QString loadErr;
    const QVector<MigrationStep> steps = SchemaMigrations::load(m_migrationsDir, &loadErr);
    bool appOpen = false;
    const auto endWhatIsLeft = [this, &appOpen] {
        // A chitra-sync that works on after an update, for an app closed before it, has the old schema.
        // The same of an index run (#641), which ends first: it has the server download.
        const QString dataDir = QFileInfo(m_dbPath).absolutePath();
        if (indexafterclose::stop(dataDir) == indexafterclose::Stop::Failed)
            return QStringLiteral("getting search ready is still at work from before the update; try again in a moment");
        switch (syncserver::stop(dataDir, /*insist=*/true)) {
        case syncserver::Stop::Failed:
            return QStringLiteral("chitra-sync is still at work from before the update; try again in a moment");
        case syncserver::Stop::AppOpen: // an older Chitra's window, on another session bus: not upgraded under it (#729)
            appOpen = true;
            return QStringLiteral("a Chitra window from before the update has it open");
        default:
            return QString();
        }
    };
    if (QString schemaErr = migrateLocked(steps, loadErr, endWhatIsLeft); !schemaErr.isEmpty()) {
        if (appOpen) {
            m_migration.status = MigrationOutcome::Status::Busy;
            schemaErr = m_migration.error = tr("Chitra is already open with this library.");
        }
        return closeFailedLocked(schemaErr, errorOut);
    }

    // WAL allows chitra-sync to write concurrently while the Qt UI reads smoothly.
    QString problem;
    return (execSql("PRAGMA journal_mode = WAL;", &problem) && execSql("PRAGMA synchronous = NORMAL;", &problem)
            && execSql("PRAGMA foreign_keys = ON;", &problem))
        || closeFailedLocked(problem, errorOut);
}

bool CatalogDb::closeFailedLocked(const QString &message, QString *errorOut) {
    if (errorOut)
        *errorOut = message;
    sqlite3_close(std::exchange(m_db, nullptr));
    return false;
}

QString CatalogDb::openAtLocked(int flags, QVector<MigrationStep> *steps, int *version) {
    if (sqlite3_open_v2(m_dbPath.toUtf8().constData(), &m_db, flags | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK)
        return QStringLiteral("cannot open %1: %2")
            .arg(m_dbPath, QString::fromUtf8(m_db ? sqlite3_errmsg(m_db) : "out of memory"));
    sqlite3_busy_timeout(m_db, kBusyTimeoutMs);
    QString loadErr;
    *steps = SchemaMigrations::load(m_migrationsDir, &loadErr);
    if (steps->isEmpty())
        return QStringLiteral("cannot read the schema: %1").arg(loadErr);
    bool ok = false;
    *version = SchemaMigrations::userVersion(m_db, &ok);
    return ok ? QString() : QStringLiteral("cannot read %1: %2").arg(m_dbPath, QString::fromUtf8(sqlite3_errmsg(m_db)));
}

bool CatalogDb::openExisting(QString *errorOut) {
    QMutexLocker locker(&m_mutex);
    if (m_db)
        return true;
    const auto fail = [&](const QString &message) { return closeFailedLocked(message, errorOut); };
    if (!QFileInfo(m_dbPath).isFile())
        return fail(QStringLiteral("no photo library at %1").arg(m_dbPath));
    QVector<MigrationStep> steps;
    int version = 0;
    if (const QString problem = openAtLocked(SQLITE_OPEN_READWRITE, &steps, &version); !problem.isEmpty())
        return fail(problem);
    if (version != steps.last().version)
        return fail(QStringLiteral("photo library schema %1 does not match expected %2")
                        .arg(version)
                        .arg(steps.last().version));
    QString problem;
    return (execSql("PRAGMA synchronous = NORMAL;", &problem) && execSql("PRAGMA foreign_keys = ON;", &problem)) || fail(problem);
}

QString CatalogDb::upgradeError(const MigrationOutcome &outcome) {
    if (outcome.status == MigrationOutcome::Status::TooNew)
        return tr("This photo library was made by a newer version of Chitra (schema %1; this version "
                  "supports up to %2). Update Chitra to open it. The library was not changed.")
            .arg(outcome.fromVersion)
            .arg(outcome.toVersion);
    if (outcome.status != MigrationOutcome::Status::Failed)
        return QString();
    QString error = tr("Couldn’t upgrade the photo library: %1. Nothing was changed.").arg(outcome.error);
    if (!outcome.backupPath.isEmpty())
        error += QLatin1Char(' ') + tr("A backup is at %1.").arg(outcome.backupPath);
    return error;
}

QString CatalogDb::migrateLocked(const QVector<MigrationStep> &steps, const QString &loadErr,
                                 const std::function<QString()> &beforeUpgrade) {
    if (steps.isEmpty()) {
        m_migration = MigrationOutcome();
        m_migration.error = loadErr.isEmpty() ? QStringLiteral("no migrations in %1").arg(m_migrationsDir) : loadErr;
    } else {
        m_migration = SchemaMigrations::migrate(m_db, m_dbPath, steps, SchemaMigrations::kMaxBackups, kBusyTimeoutMs,
                                                beforeUpgrade);
    }
    const QString schemaErr = upgradeError(m_migration);
    if (!schemaErr.isEmpty())
        qWarning("catalog.db: %s", qPrintable(schemaErr));
    return schemaErr;
}

bool CatalogDb::openReadOnly(QString *errorOut) {
    return openForReading(errorOut, nullptr);
}

bool CatalogDb::upgradeAndOpenReadOnly(QString *errorOut, const std::function<QString()> &atWork) {
    return openForReading(errorOut, &atWork);
}

bool CatalogDb::openForReading(QString *errorOut, const std::function<QString()> *atWork) {
    QMutexLocker locker(&m_mutex);
    if (m_db)
        return true;
    const auto fail = [&](const QString &message) { return closeFailedLocked(message, errorOut); };
    if (!QFileInfo(m_dbPath).isFile())
        return fail(QStringLiteral("no photo library at %1. Open Chitra and sign in first.").arg(m_dbPath));
    QVector<MigrationStep> steps;
    int version = 0;
    if (const QString problem = openAtLocked(SQLITE_OPEN_READONLY, &steps, &version); !problem.isEmpty())
        return fail(problem);
    if (version > steps.last().version)
        return fail(QStringLiteral("the photo library was made by a newer version of Chitra (schema %1; this "
                                   "version supports up to %2). Update Chitra.")
                        .arg(version)
                        .arg(steps.last().version));
    if (version == steps.last().version) {
        if (atWork)
            m_migration = {MigrationOutcome::Status::UpToDate, version, version, {}, {}, {}};
        return true;
    }
    if (!atWork)
        return fail(QStringLiteral("the photo library is at schema %1 and this version needs %2. "
                                   "Open the Chitra window once to upgrade it.")
                        .arg(version)
                        .arg(steps.last().version));
    sqlite3_close(std::exchange(m_db, nullptr));
    // An upgrade that ran and failed is not tried again by this process (`chitra mcp` lives long): each try
    // would take a backup and drop the oldest. The same error instead. One that never got as far, such as
    // for a lock that wasn't let go of in time, may be tried again.
    static QMutex failedMutex;
    static QHash<QString, MigrationOutcome> failed;
    const QString key = m_dbPath + QLatin1Char('\n') + m_migrationsDir;
    if (QMutexLocker failedLock(&failedMutex); failed.contains(key)) {
        m_migration = failed.value(key);
        return fail(upgradeError(m_migration));
    }
    // Only alone: what else uses the library is left alone too (#704).
    if (const QString busy = *atWork ? (*atWork)() : QString(); !busy.isEmpty()) {
        locker.unlock();
        if (openForReading(nullptr, nullptr)) { // whoever is at work may have upgraded it meanwhile
            m_migration = {MigrationOutcome::Status::UpToDate, steps.last().version, steps.last().version, {}, {}, {}};
            return true;
        }
        m_migration = {MigrationOutcome::Status::Busy, version, steps.last().version, {}, {}, busy};
        if (errorOut)
            *errorOut = busy;
        return false;
    }
    // Upgraded on a connection that may write, as the window would, and read on one that can't. The
    // version is read again under the migration lock, so of two that get here, one migrates.
    if (sqlite3_open_v2(m_dbPath.toUtf8().constData(), &m_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr)
        != SQLITE_OK)
        return fail(QStringLiteral("cannot open %1 to upgrade it: %2")
                        .arg(m_dbPath, QString::fromUtf8(m_db ? sqlite3_errmsg(m_db) : "out of memory")));
    sqlite3_busy_timeout(m_db, kBusyTimeoutMs);
    if (const QString why = migrateLocked(steps, {}, {}); !why.isEmpty()) {
        if (m_migration.status == MigrationOutcome::Status::Failed && !m_migration.backupPath.isEmpty()) {
            QMutexLocker failedLock(&failedMutex);
            failed.insert(key, m_migration);
        }
        return fail(why);
    }
    sqlite3_close(std::exchange(m_db, nullptr));
    locker.unlock();
    return openForReading(errorOut, nullptr);
}

void CatalogDb::close() {
    QMutexLocker locker(&m_mutex);
    if (m_db) {
        sqlite3_finalize(std::exchange(m_assetStmt, nullptr));
        sqlite3_finalize(std::exchange(m_cachePathStmt, nullptr));
        sqlite3_finalize(std::exchange(m_viewerPathsStmt, nullptr));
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

bool CatalogDb::hasSharedAlbumsSourceLocked() const {
    return Read(m_db, "SELECT 1 FROM sources WHERE kind = 'icloud_shared' LIMIT 1;", m_readFailed).next();
}

bool CatalogDb::upsertSource(const SourceInfo &source) {
    QMutexLocker locker(&m_mutex);
    const char *sql =
        "INSERT INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms) "
        "VALUES (?1, ?2, ?3, ?4, ?5) "
        "ON CONFLICT(source_id) DO UPDATE SET "
        "kind = excluded.kind, label = excluded.label, config_json = excluded.config_json;";

    return SqlStatement(m_db, sql).bind(source.sourceId, source.kind, source.label,
              source.configJson.isEmpty() ? QStringLiteral("{}") : source.configJson, source.lastOpenedEpochMs).run();
}

bool CatalogDb::setNewPhotosCutoff(const QString &sourceId, qint64 epochMs) {
    QMutexLocker locker(&m_mutex);
    const char *sql = "UPDATE sources SET last_opened_epoch_ms = ?1 WHERE source_id = ?2;";
    return SqlStatement(m_db, sql).bind(epochMs, sourceId).run();
}

QVector<SourceInfo> CatalogDb::listSources(bool withCounts) const {
    QMutexLocker locker(&m_mutex);
    QVector<SourceInfo> out;

    Read stmt(m_db,
              QStringLiteral("SELECT s.source_id, s.kind, s.label, s.config_json, s.last_opened_epoch_ms, %1 "
                             "FROM sources s "
                             "WHERE s.kind != 'icloud_shared' "
                             "ORDER BY CASE s.kind WHEN 'icloud' THEN 0 ELSE 1 END, s.label COLLATE NOCASE;")
                  .arg(withCounts ? QStringLiteral("(SELECT COUNT(*) FROM assets a WHERE a.source_id = s.source_id "
                                                   "AND a.is_deleted = 0 AND a.is_hidden = 0)")
                                  : QStringLiteral("0")),
              m_readFailed);
    while (stmt.next()) {
        SourceInfo s;
        s.sourceId = stmt.text(0);
        s.kind = stmt.text(1);
        s.label = stmt.text(2);
        s.configJson = stmt.text(3);
        s.lastOpenedEpochMs = stmt.integer(4);
        s.itemCount = stmt.integer(5);
        out.push_back(std::move(s));
    }
    return out;
}

QVector<LightAsset> CatalogDb::loadLightAssets(const QString &sourceFilter, bool favoritesOnly) const {
    QMutexLocker locker(&m_mutex);
    QVector<LightAsset> out;
    SqlStatement stmt(m_db, QStringLiteral(CHITRA_LIGHT_ASSETS "WHERE a.is_deleted = 0 AND a.is_hidden = 0%1%2 "
                                           "ORDER BY a.local_day DESC, a.capture_epoch_ms DESC, a.asset_id DESC;")
                                .arg(sourceSql(sourceFilter, QLatin1String("a.source_id"), hasSharedAlbumsSourceLocked()),
                                     favoritesOnly ? QStringLiteral(" AND a.is_favorite = 1") : QString()));
    stmt.bind(sourceFilter);
    while (stmt.next())
        out.push_back(rowToLightAsset(stmt));
    return out;
}

bool CatalogDb::beginRead() {
    QMutexLocker locker(&m_mutex);
    m_readFailed = false;
    return m_db && sqlite3_exec(m_db, "BEGIN;", nullptr, nullptr, nullptr) == SQLITE_OK;
}

void CatalogDb::endRead() {
    QMutexLocker locker(&m_mutex);
    if (m_db && !sqlite3_get_autocommit(m_db))
        sqlite3_exec(m_db, "COMMIT;", nullptr, nullptr, nullptr);
}

bool CatalogDb::readFailed() const {
    QMutexLocker locker(&m_mutex);
    return m_readFailed;
}

QVector<QPair<int, int>> CatalogDb::loadDayCounts(const CatalogFilter &filter) const {
    QMutexLocker locker(&m_mutex);
    QVector<QPair<int, int>> out;
    const Library library = filter.viewLibrary();
    QString sql;
    if (filter.isAlbum()) {
        sql = QStringLiteral(
            "SELECT a.local_day, COUNT(*) "
            "FROM album_assets aa "
            "CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id "
            "WHERE aa.source_id IN (?1, 'upload') AND aa.album_id = ?2 AND %1%2 "
            "GROUP BY a.local_day ORDER BY a.local_day DESC;")
                  .arg(visibleSql(filter, QLatin1String("a.")), librarySql(library, QLatin1String("a.")));
    } else {
        const QString where = countedSql(filter);
        if (filter.deletedOnly) // its partial index holds source_id, zone_name and only these rows
            sql = QStringLiteral("SELECT local_day, COUNT(*) FROM assets INDEXED BY idx_assets_recently_deleted "
                                 "WHERE %1%2%3 GROUP BY local_day")
                      .arg(where, sourceSql(filter.sourceId, QLatin1String("source_id"), hasSharedAlbumsSourceLocked()),
                           librarySql(library, QLatin1String("")));
        else if (!filter.sourceId.isEmpty())
            sql = QStringLiteral("SELECT local_day, COUNT(*) FROM assets WHERE %1 AND source_id = ?1%2 GROUP BY local_day")
                      .arg(where, librarySql(library, QLatin1String("")));
        else
            sql = libraryCountSql(QStringLiteral("local_day"), QString(), where, hasSharedAlbumsSourceLocked(), library);
        if (filter.isBursts())
            sql = QStringLiteral("WITH days(local_day, n) AS (%1 UNION ALL %2 GROUP BY local_day) "
                                 "SELECT local_day, SUM(n) FROM days GROUP BY local_day HAVING SUM(n) > 0")
                      .arg(sql, otherFramesSql(QStringLiteral("local_day, -COUNT(*)"), filter, hasSharedAlbumsSourceLocked()));
        sql += QStringLiteral(" ORDER BY local_day DESC;");
    }

    Read stmt(m_db, sql, m_readFailed);
    if (filter.isAlbum())
        stmt.bind(filter.albumSourceId, filter.albumId);
    else
        stmt.bind(filter.sourceId);
    while (stmt.next())
        out.push_back({int(stmt.integer(0)), int(stmt.integer(1))});
    return out;
}

qint64 CatalogDb::maxAssetRowid() const {
    QMutexLocker locker(&m_mutex);
    return Read(m_db, "SELECT COALESCE(MAX(rowid), 0) FROM assets;", m_readFailed).number();
}

qint64 CatalogDb::revision() const {
    QMutexLocker locker(&m_mutex);
    return Read(m_db, "SELECT revision FROM catalog_revision;", m_readFailed).number();
}

bool CatalogDb::streamGridAssets(const CatalogFilter &filter, qint64 afterRowid,
                                 const std::function<bool(const GridAssetRow &)> &sink) const {
    QMutexLocker locker(&m_mutex);

    const Library library = filter.viewLibrary();
    QString sql = QStringLiteral(
        "SELECT a.source_id, a.asset_id, COALESCE(m.filename, ''), COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum, ''), "
        "       a.edited_checksum, "
        "       a.capture_epoch_ms, a.added_epoch_ms, a.local_day, COALESCE(m.width, 0), COALESCE(m.height, 0), "
        "       a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments, a.zone_name, "
        "       a.duration_ms, a.tz_offset_sec, "
        // What the hero picker asks of the name (FlagScreenshotName, FlagPngName), so it reads no text.
        "       COALESCE(m.filename LIKE 'screenshot%' OR m.filename LIKE 'screen shot%' OR m.filename LIKE 'rpreplay%', 0), "
        "       COALESCE(m.filename LIKE '%.png', 0) "
        "FROM assets a "
        "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id ");
    const QString visible = visibleSql(filter, QLatin1String("a."));
    if (filter.hits) {
        // Each photo found by primary key, as query::Catalog::match does.
        sql.replace(QLatin1String("FROM assets a "),
                    QLatin1String("FROM json_each(?5) r CROSS JOIN assets a ON a.source_id = json_extract(r.value, '$[0]') "
                                  "AND a.asset_id = json_extract(r.value, '$[1]') "));
        sql += QStringLiteral("WHERE ") + visible + viewFilterSql(filter, QLatin1String("a."));
    } else if (filter.isAlbum()) {
        // Files waiting to upload into the album are members too, as 'upload' placeholders.
        // An album reads its memberships first and each asset by primary key; CROSS JOIN
        // keeps SQLite from walking the whole library index instead (see listAlbums).
        sql.replace(QLatin1String("FROM assets a "),
                    QLatin1String("FROM album_assets aa "
                                  "CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id "));
        sql += QStringLiteral("WHERE aa.source_id IN (?3, 'upload') AND aa.album_id = ?4 AND ") + visible;
        if (afterRowid >= 0)
            sql += QStringLiteral(" AND a.rowid > ?2");
    } else {
        // A delta read walks the rowid range; the unary + keeps SQLite from scanning the
        // whole (is_deleted, is_hidden, ...) index instead.
        if (filter.deletedOnly) {
            // Its partial index holds only these rows; the planner would otherwise walk every
            // deleted row (all the photos ever removed) through idx_assets_active_sort.
            sql.replace(QLatin1String("FROM assets a "), QLatin1String("FROM assets a INDEXED BY idx_assets_recently_deleted "));
            sql += QStringLiteral("WHERE ") + visible
                + (afterRowid >= 0 ? QStringLiteral(" AND a.rowid > ?2") : QString());
        } else if (afterRowid >= 0)
            sql += QStringLiteral("WHERE a.rowid > ?2 AND ") + visibleSql(filter, QLatin1String("+a."));
        else
            sql += QStringLiteral("WHERE ") + visible;
        sql += sourceSql(filter.sourceId, QLatin1String("a.source_id"), hasSharedAlbumsSourceLocked());
        sql += viewFilterSql(filter, QLatin1String("a."));
    }
    sql += librarySql(library, QLatin1String("a."));
    sql += filter.hits && filter.hits->ranked
        ? QStringLiteral(" ORDER BY r.key;")
        : QStringLiteral(" ORDER BY a.local_day DESC, a.capture_epoch_ms DESC, a.asset_id DESC;");

    const std::string hits = filter.hits ? filter.hits->keys.json() : std::string();
    Read stmt(m_db, sql, m_readFailed);
    stmt.bind(filter.sourceId, afterRowid, filter.albumSourceId, filter.albumId, hits);
    while (stmt.next()) {
        GridAssetRow row{{}, stmt.bytes(0), stmt.bytes(1), stmt.bytes(2), stmt.bytes(3), stmt.bytes(4)};
        GridAsset &g = row.asset;
        g.captureEpochMs = stmt.integer(5);
        g.setAddedEpochMs(stmt.integer(6));
        g.localDay = stmt.integer(7);
        g.setSize(stmt.integer(8), stmt.integer(9));
        g.flags = assetFlags(stmt, 10, 14);
        if (stmt.integer(17) != 0) g.flags |= FlagScreenshotName;
        if (stmt.integer(18) != 0) g.flags |= FlagPngName;
        if (g.flags & FlagVideo)
            g.durationSec = durationSecFromMs(stmt.integer(15));
        g.setTzOffsetSec(stmt.integer(16));
        if (!sink(row))
            return true;
    }
    return stmt.done();
}

std::optional<LightAsset> CatalogDb::getAsset(const QString &sourceId, const QString &assetId) const {
    QMutexLocker locker(&m_mutex);
    SqlStatement stmt(m_db, CHITRA_LIGHT_ASSETS "WHERE a.source_id = ?1 AND a.asset_id = ?2 LIMIT 1;", &m_assetStmt);
    stmt.bind(sourceId, assetId);
    return stmt.next() ? std::optional(rowToLightAsset(stmt)) : std::nullopt;
}

bool CatalogDb::mayLeaveApp(const QString &sourceId, const QString &assetId) const {
    QMutexLocker locker(&m_mutex);
    return SqlStatement(m_db, "SELECT 1 FROM assets a JOIN sources s ON s.source_id = a.source_id "
                              "WHERE a.source_id = ?1 AND a.asset_id = ?2 AND a.is_deleted = 0 AND a.is_hidden != 1 "
                              "AND s.kind IN ('icloud', 'icloud_shared') AND NOT EXISTS "
                              "(SELECT 1 FROM pending_deletions WHERE source_id = ?1 AND asset_id = ?2);")
        .bind(sourceId, assetId)
        .next();
}

QVector<CatalogDb::AlbumCandidate> CatalogDb::albumCandidates(const QStringList &assetIds) const {
    QVector<AlbumCandidate> found;
    found.reserve(assetIds.size());
    for (const QString &assetId : assetIds) {
        // Hidden and deleted photos look like unknown ones, as everywhere on the command line.
        AlbumCandidate candidate{assetId, {}, QStringLiteral("no photo with this id")};
        if (mayLeaveApp(QStringLiteral("icloud"), assetId)) {
            QMutexLocker locker(&m_mutex);
            SqlStatement photo(m_db, "SELECT a.zone_name, m.filename FROM assets a LEFT JOIN masters m "
                                     "ON m.source_id = a.source_id AND m.master_id = a.master_id "
                                     "WHERE a.source_id = 'icloud' AND a.asset_id = ?1;");
            if (photo.bind(assetId).next()) {
                candidate.filename = photo.text(1);
                // The Personal and the Shared Library, as the sidecar's album_candidates.
                const QString zone = photo.text(0);
                candidate.problem = zone == QLatin1String("PrimarySync") || zone.startsWith(QLatin1String("SharedSync"))
                    ? QString()
                    : QStringLiteral("not in the Personal or the Shared Library");
            }
        } else if (mayLeaveApp(QStringLiteral("icloud_shared"), assetId)) {
            candidate.problem = QStringLiteral("in a Shared Album: only photos of your own library can be added");
        }
        found.push_back(candidate);
    }
    return found;
}

QStringList CatalogDb::removablePosts(const QString &albumId, const QStringList &assetIds) const {
    QSet<QString> removable;
    {
        QMutexLocker locker(&m_mutex);
        SqlStatement posts(m_db, "SELECT asset_id FROM album_assets "
                                 "WHERE source_id = 'icloud_shared' AND album_id = ?1 AND can_remove = 1;");
        posts.bind(albumId);
        while (posts.next())
            removable.insert(posts.text(0));
    }
    QStringList found;
    for (const QString &assetId : assetIds) {
        if (removable.contains(assetId))
            found << assetId;
    }
    return found;
}

QString CatalogDb::uploadPath(const QString &placeholderId) const {
    QMutexLocker locker(&m_mutex);
    bool ok = false;
    const qint64 uploadId = placeholderId.startsWith(QLatin1Char('u')) ? placeholderId.mid(1).toLongLong(&ok) : 0;
    if (!ok)
        return {};
    SqlStatement stmt(m_db, "SELECT path FROM upload_queue WHERE upload_id = ?1;");
    return stmt.bind(uploadId).next() ? stmt.text(0) : QString();
}

QVector<std::tuple<qint64, QString, QString, QString>> CatalogDb::pendingUploads() const {
    QMutexLocker locker(&m_mutex);
    QVector<std::tuple<qint64, QString, QString, QString>> out;
    SqlStatement stmt(m_db, "SELECT upload_id, path, state, error_code FROM upload_queue ORDER BY upload_id;");
    while (stmt.next())
        out.push_back({stmt.integer(0), stmt.text(1), stmt.text(2), stmt.text(3)});
    return out;
}

int CatalogDb::countAssets(const QString &sourceFilter, bool favoritesOnly) const {
    CatalogFilter filter;
    filter.sourceId = sourceFilter;
    filter.favoritesOnly = favoritesOnly;
    return countAssetsForFilter(filter);
}

int CatalogDb::countAssetsForFilter(const CatalogFilter &filter) const {
    if (filter.isAlbum())
        return countAlbumAssets(filter);
    QMutexLocker locker(&m_mutex);

    const QString &sourceFilter = filter.sourceId;
    // The sidebar counts Recently Added and Edited on every catalog update; their partial
    // indexes (migration 009) read only matching rows, but the planner prefers the
    // is_deleted/is_hidden equality on idx_assets_active_sort unless told.
    QString hint;
    if (filter.addedSinceMs > 0)
        hint = QStringLiteral(" INDEXED BY idx_assets_added");
    else if (filter.editedOnly)
        hint = QStringLiteral(" INDEXED BY idx_assets_edited");
    const QString where = countedSql(filter);
    const Library library = filter.viewLibrary();
    QString sql;
    if (filter.deletedOnly) { // its partial index holds source_id, zone_name and only these rows
        sql = QStringLiteral("SELECT COUNT(*) FROM assets INDEXED BY idx_assets_recently_deleted WHERE %1").arg(where)
            + sourceSql(sourceFilter, QLatin1String("source_id"), hasSharedAlbumsSourceLocked())
            + librarySql(library, QLatin1String(""));
    } else if (!sourceFilter.isEmpty()) {
        sql = QStringLiteral("SELECT COUNT(*) FROM assets%1 WHERE %2 AND source_id = ?1").arg(hint, where);
        // The Shared Library's photos all belong to the iCloud source.
        const QString shared = libraryCountSql(QString(), QString(), where, false, Library::Shared);
        if (library == Library::Shared)
            sql = shared;
        else if (library == Library::Personal)
            sql = QStringLiteral("SELECT (%1) - (%2)").arg(sql, shared);
    } else if (!hint.isEmpty() && library == Library::Both) { // these partial indexes hold source_id, so leaving rows out is cheap
        sql = QStringLiteral("SELECT COUNT(*) FROM assets%1 WHERE %2").arg(hint, where)
            + sourceSql({}, QLatin1String("source_id"), hasSharedAlbumsSourceLocked());
    } else {
        sql = libraryCountSql(QString(), hint, where, hasSharedAlbumsSourceLocked(), library);
    }
    if (filter.isBursts())
        sql = QStringLiteral("SELECT (%1) - (%2)").arg(sql, otherFramesSql(QStringLiteral("COUNT(*)"), filter, hasSharedAlbumsSourceLocked()));
    return Read(m_db, sql, m_readFailed).bind(sourceFilter).number();
}

QHash<QString, qint64> CatalogDb::loadDeletedExpiry() const {
    QMutexLocker locker(&m_mutex);
    QHash<QString, qint64> out;
    Read stmt(m_db, "SELECT source_id, asset_id, expunge_epoch_ms FROM assets INDEXED BY idx_assets_recently_deleted "
                    "WHERE in_recently_deleted != 0 AND is_deleted = 1 AND is_hidden != 1 AND expunge_epoch_ms > 0;",
              m_readFailed);
    while (stmt.next())
        out.insert(stmt.text(0) + QLatin1Char('|') + stmt.text(1), stmt.integer(2));
    return out;
}

QString CatalogDb::mergedInto(const QHash<QString, QString> &targets, const QString &id) {
    // A merge can lead to a person merged since. It ends early at one iCloud didn't send, and
    // a circle (which would hide everyone in it) counts as no merge.
    QString at = id;
    for (qsizetype steps = 0; steps <= targets.size(); ++steps) {
        const auto target = targets.constFind(at);
        if (target == targets.constEnd() || !targets.contains(*target))
            return at;
        at = *target;
    }
    return id;
}

QVector<NamedPerson> CatalogDb::loadNamedPeople(QHash<QString, QString> *merged) const {
    QMutexLocker locker(&m_mutex);
    QVector<NamedPerson> out;
    QHash<QString, QString> targets;
    Read people(m_db, "SELECT person_id, CASE WHEN full_name <> '' THEN full_name ELSE display_name END, merge_target, "
                      "detection_type FROM people WHERE source_id = 'icloud';", m_readFailed);
    while (people.next()) {
        NamedPerson person{people.text(0), people.text(1), {}, {}, people.integer(3) == 3};
        targets.insert(person.id, people.text(2));
        if (!person.name.isEmpty())
            out.append(std::move(person));
    }
    out.removeIf([&](const NamedPerson &person) { return mergedInto(targets, person.id) != person.id; });
    if (out.isEmpty())
        return out;
    std::sort(out.begin(), out.end(), [](const NamedPerson &a, const NamedPerson &b) {
        const int order = a.name.compare(b.name, Qt::CaseInsensitive);
        return order != 0 ? order < 0 : a.id < b.id;
    });

    // Their own picture, or else one of somebody merged into them.
    QHash<QString, QStringList> sources;
    for (auto it = targets.cbegin(); it != targets.cend(); ++it) {
        if (!it->isEmpty()) {
            if (const QString into = mergedInto(targets, it.key()); into != it.key()) {
                sources[into] << it.key();
                if (merged)
                    merged->insert(it.key(), into);
            }
        }
    }
    Read crop(m_db, "SELECT crop_id, checksum FROM face_crops WHERE source_id = 'icloud' AND person_id = ?1 "
                    "AND cached = 1 ORDER BY crop_id LIMIT 1;", m_readFailed);
    for (NamedPerson &person : out) {
        QStringList from = sources.value(person.id);
        from.sort();
        from.prepend(person.id);
        for (const QString &id : std::as_const(from)) {
            crop.again();
            if (crop.bind(id).next()) {
                person.crop = crop.text(0);
                person.cropVersion = crop.text(1);
            }
            if (!person.crop.isEmpty())
                break;
        }
    }
    return out;
}

int CatalogDb::countAlbumAssets(const CatalogFilter &filter) const {
    QMutexLocker locker(&m_mutex);
    const QString sql = QStringLiteral(
        "SELECT COUNT(*) FROM album_assets aa "
        "CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id "
        "WHERE aa.source_id IN (?1, 'upload') AND aa.album_id = ?2 AND ")
        + visibleSql(filter, QLatin1String("a.")) + librarySql(filter.viewLibrary(), QLatin1String("a."));
    return Read(m_db, sql, m_readFailed).bind(filter.albumSourceId, filter.albumId).number();
}

int CatalogDb::countNewSince(const QString &sourceFilter, qint64 sinceEpochMs, qint64 *newestAddedMs,
                             Library library) const {
    if (newestAddedMs)
        *newestAddedMs = 0;
    if (sinceEpochMs <= 0)
        return 0;
    QMutexLocker locker(&m_mutex);

    // Runs on every catalog update: idx_assets_added (migration 009) reads only the new rows.
    const QString sql = QStringLiteral(
        "SELECT COUNT(*), MAX(added_epoch_ms) FROM assets INDEXED BY idx_assets_added "
        "WHERE is_deleted = 0 AND is_hidden = 0 AND added_epoch_ms > ?2")
        + sourceSql(sourceFilter, QLatin1String("source_id"), hasSharedAlbumsSourceLocked())
        + librarySql(library, QLatin1String(""));
    Read stmt(m_db, sql, m_readFailed);
    stmt.bind(sourceFilter, sinceEpochMs);
    if (!stmt.next())
        return 0;
    if (newestAddedMs)
        *newestAddedMs = stmt.integer(1);
    return stmt.integer(0);
}

bool CatalogDb::hasSharedLibrary() const {
    QMutexLocker locker(&m_mutex);
    const QString sql = QStringLiteral("SELECT 1 FROM assets INDEXED BY idx_assets_shared_library "
                                       "WHERE is_deleted = 0 AND is_hidden = 0%1 LIMIT 1;")
                            .arg(librarySql(Library::Shared, QLatin1String("")));
    return Read(m_db, sql, m_readFailed).next();
}

QVector<AlbumInfo> CatalogDb::listAlbums(const QString &sourceFilter, Library library,
                                         QString *error) const {
    QMutexLocker locker(&m_mutex);
    QVector<AlbumInfo> out;

    // One pass over album_assets for every album's live count and newest activity.
    // CROSS JOIN pins the join order: walk the memberships and look each asset up by
    // primary key. Left to itself (no ANALYZE stats) SQLite walked every library asset
    // per album instead, taking hundreds of ms on large multi-album libraries (#perf).
    QString sql = QStringLiteral(
        "SELECT al.source_id, al.album_id, al.zone_name, al.kind, al.title, al.parent_id, "
        "       al.position, al.sort_ascending, "
        // Not the picture of a photo that was hidden or deleted since.
        "       CASE WHEN EXISTS (SELECT 1 FROM assets v WHERE v.source_id = al.source_id AND v.asset_id = al.cover_asset_id "
        "                         AND (v.is_deleted = 1 OR v.is_hidden = 1)) THEN '' ELSE al.cover_asset_id END, "
        "       CASE WHEN al.kind = 'folder' THEN 0 ELSE COALESCE(c.n, 0) END, "
        "       CASE WHEN al.kind = 'folder' THEN 0 ELSE COALESCE(c.last_ms, 0) END, "
        "       al.updated_epoch_ms, al.can_post "
        "FROM albums al "
        "LEFT JOIN (SELECT aa.source_id, aa.album_id, COUNT(*) AS n, "
        "                  MAX(CASE WHEN aa.added_epoch_ms > a.capture_epoch_ms "
        "                           THEN aa.added_epoch_ms ELSE a.capture_epoch_ms END) AS last_ms "
        "           FROM album_assets aa "
        "           CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id "
        "           WHERE a.is_deleted = 0 AND a.is_hidden != 1%1 "
        "           GROUP BY aa.source_id, aa.album_id) c "
        "       ON c.source_id = al.source_id AND c.album_id = al.album_id "
        "WHERE al.is_deleted = 0")
        .arg(library == Library::Both ? QString() // Shared Albums belong to neither library
             : QStringLiteral(" AND (aa.source_id = 'icloud_shared' OR (1%1))").arg(librarySql(library, QLatin1String("a."))));
    sql += sourceFilter.isEmpty() ? QString() : QStringLiteral(" AND al.source_id = ?1");
    sql += QStringLiteral(" ORDER BY al.parent_id, al.position, al.title COLLATE NOCASE;");

    Read stmt(m_db, sql, m_readFailed);
    stmt.bind(sourceFilter);
    while (stmt.next()) {
        AlbumInfo a;
        a.sourceId = stmt.text(0);
        a.albumId = stmt.text(1);
        a.zoneName = stmt.text(2);
        a.kind = stmt.text(3);
        a.title = stmt.text(4);
        a.parentId = stmt.text(5);
        a.position = stmt.integer(6);
        a.sortAscending = stmt.integer(7) != 0;
        a.coverAssetId = stmt.text(8);
        a.itemCount = stmt.integer(9);
        a.remoteUpdatedEpochMs = stmt.integer(11);
        a.lastUpdatedEpochMs = qMax(stmt.integer(10), a.remoteUpdatedEpochMs);
        a.canPost = stmt.integer(12) != 0;
        out.push_back(std::move(a));
    }
    if (stmt.failed() && error)
        *error = stmt.error();
    return out;
}

bool CatalogDb::upsertAlbum(const AlbumInfo &album) {
    QMutexLocker locker(&m_mutex);
    if (!m_db || album.albumId.isEmpty())
        return false;
    const char *sql =
        "INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id, "
        "                    position, sort_ascending, cover_asset_id, item_count, updated_epoch_ms, is_deleted) "
        "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, 0) "
        "ON CONFLICT(source_id, album_id) DO UPDATE SET "
        "zone_name = excluded.zone_name, kind = excluded.kind, title = excluded.title, "
        "parent_id = excluded.parent_id, position = excluded.position, "
        "sort_ascending = excluded.sort_ascending, cover_asset_id = excluded.cover_asset_id, "
        "item_count = excluded.item_count, "
        "updated_epoch_ms = CASE WHEN excluded.updated_epoch_ms > 0 THEN excluded.updated_epoch_ms ELSE albums.updated_epoch_ms END, "
        "is_deleted = 0;";
    return SqlStatement(m_db, sql)
        .bind(album.sourceId, album.albumId, album.zoneName, album.kind.isEmpty() ? QStringLiteral("album") : album.kind,
              album.title, album.parentId, album.position, album.sortAscending ? 1 : 0, album.coverAssetId, album.itemCount,
              album.remoteUpdatedEpochMs)
        .run();
}

bool CatalogDb::replaceAlbumAssets(const QString &sourceId, const QString &albumId, const QStringList &assetIds) {
    QMutexLocker locker(&m_mutex);
    if (!m_db || albumId.isEmpty() || !execSql("BEGIN IMMEDIATE;"))
        return false;
    bool ok = SqlStatement(m_db, "DELETE FROM album_assets WHERE source_id = ?1 AND album_id = ?2;").bind(sourceId, albumId).run();
    {
        SqlStatement insert(m_db, "INSERT OR REPLACE INTO album_assets (source_id, album_id, asset_id, position, is_key_asset) "
                                  "VALUES (?1, ?2, ?3, ?4, ?5);");
        for (int i = 0; ok && i < assetIds.size(); ++i) {
            insert.again();
            ok = insert.bind(sourceId, albumId, assetIds.at(i), i, i == 0).run();
        }
    }
    ok = ok && SqlStatement(m_db, "UPDATE albums SET item_count = ?1, "
                                  "cover_asset_id = CASE WHEN cover_asset_id = '' THEN ?2 ELSE cover_asset_id END "
                                  "WHERE source_id = ?3 AND album_id = ?4;")
                   .bind(assetIds.size(), assetIds.value(0), sourceId, albumId)
                   .run();
    execSql(ok ? "COMMIT;" : "ROLLBACK;");
    return ok;
}

QVector<int> CatalogDb::countMediaKinds(Library library) const {
    QMutexLocker locker(&m_mutex);
    QVector<int> out(kMediaKindCount, 0);
    // Runs on every catalog update, so it reads idx_assets_media_kinds (migration 008), which
    // holds only visible photos with a kind; the planner won't pick a partial index for it.
    // A library has a handful of kind combinations, so the bits are summed here.
    const QString sql = libraryCountSql(QStringLiteral("media_kinds"), QStringLiteral(" INDEXED BY idx_assets_media_kinds"),
                                        QStringLiteral("media_kinds != 0 AND is_deleted = 0 AND is_hidden = 0"),
                                        hasSharedAlbumsSourceLocked(), library);
    Read stmt(m_db, sql, m_readFailed);
    while (stmt.next()) {
        const int kinds = stmt.integer(0);
        const int count = stmt.integer(1);
        for (int i = 0; i < kMediaKindCount; ++i) {
            if (kinds & (1 << i))
                out[i] += count;
        }
    }
    CatalogFilter bursts;
    bursts.library = library;
    bursts.mediaKinds = MediaBurst;
    out[qCountTrailingZeroBits(unsigned(MediaBurst))]
        -= Read(m_db, otherFramesSql(QStringLiteral("COUNT(*)"), bursts, hasSharedAlbumsSourceLocked()), m_readFailed).number();
    return out;
}

BurstCounts CatalogDb::loadBurstCounts() const {
    QMutexLocker locker(&m_mutex);
    BurstCounts out;
    // Two libraries can each have the burst. The top photo is the sidecar's choice (_fold_bursts in db.py).
    Read stmt(m_db, "SELECT a.source_id, MAX(CASE WHEN a.burst_top != 0 THEN a.asset_id END) AS top, "
                    "       SUM(a.is_hidden = 2 OR a.burst_top != 0), COUNT(*) "
                    "FROM assets a INDEXED BY idx_assets_burst "
                    "WHERE a.burst_id != '' AND a.is_deleted = 0 AND a.is_hidden != 1 "
                    // A frame with a tile that iCloud doesn't count as the burst's is in no stack.
                    "AND (a.is_hidden = 2 OR a.burst_top != 0 OR (a.media_kinds & 64) != 0) "
                    "GROUP BY a.burst_id, a.source_id, a.zone_name HAVING COUNT(*) > 1 AND top IS NOT NULL;",
              m_readFailed);
    while (stmt.next()) {
        const QString key = stmt.text(0) + QLatin1Char('|') + stmt.text(1);
        if (const int folded = int(stmt.integer(2)); folded > 1)
            out.folded.insert(key, folded);
        out.whole.insert(key, int(stmt.integer(3)));
    }
    return out;
}

QVector<LightAsset> CatalogDb::loadBurstFrames(const QString &sourceId, const QString &assetId, bool whole) const {
    QMutexLocker locker(&m_mutex);
    QVector<LightAsset> out;
    // The unary + keeps SQLite on idx_assets_burst.
    SqlStatement stmt(m_db, CHITRA_LIGHT_ASSETS
                      "WHERE a.burst_id != '' AND a.burst_id = (SELECT burst_id FROM assets WHERE source_id = ?1 AND asset_id = ?2 "
                      "                                            AND burst_top != 0 AND is_hidden = 0 AND is_deleted = 0) "
                      "AND +a.source_id = ?1 AND a.zone_name = (SELECT zone_name FROM assets WHERE source_id = ?1 AND asset_id = ?2) "
                      "AND +a.is_deleted = 0 AND +a.is_hidden != 1 AND (+a.is_hidden = 2 OR a.asset_id = ?2 OR (?3 AND (a.media_kinds & 64) != 0)) "
                      "ORDER BY a.capture_epoch_ms, a.asset_id;");
    stmt.bind(sourceId, assetId, whole);
    while (stmt.next())
        out.push_back(rowToLightAsset(stmt));
    return out;
}

QVector<LightAsset> CatalogDb::stillThere(const QVector<LightAsset> &photos) const {
    QMutexLocker locker(&m_mutex);
    QVector<LightAsset> out;
    for (const LightAsset &photo : photos) {
        SqlStatement stmt(m_db, CHITRA_LIGHT_ASSETS
                          "WHERE a.source_id = ?1 AND a.asset_id = ?2 AND a.is_deleted = 0 AND a.is_hidden != 1;");
        stmt.bind(photo.sourceId, photo.assetId);
        if (stmt.next())
            out.push_back(rowToLightAsset(stmt));
    }
    return out;
}

int CatalogDb::countGeoAssets(Library library) const {
    QMutexLocker locker(&m_mutex);
    const QString sql = libraryCountSql(QString(), QString(),
                                        QStringLiteral("is_deleted = 0 AND is_hidden = 0 "
                                                       "AND latitude IS NOT NULL AND longitude IS NOT NULL"),
                                        hasSharedAlbumsSourceLocked(), library);
    return Read(m_db, sql, m_readFailed).number();
}

QVector<CatalogDb::Contributor> CatalogDb::loadContributors(const QString &sourceId, const QString &assetId) const {
    QMutexLocker locker(&m_mutex);
    QVector<Contributor> out;
    SqlStatement stmt(m_db,
                      "SELECT trim(m.given_name || ' ' || m.family_name) AS name, m.is_me FROM assets a "
                      "CROSS JOIN asset_contributors c ON c.asset_row = a.rowid "
                      "CROSS JOIN library_members m ON m.member = c.member "
                      "WHERE a.source_id = ?1 AND a.asset_id = ?2 AND name != '' ORDER BY c.member;");
    stmt.bind(sourceId, assetId);
    while (stmt.next())
        out.push_back({stmt.text(0), stmt.integer(1) != 0});
    return out;
}

std::optional<GeoBounds> CatalogDb::geoBounds(Library library) const {
    QMutexLocker locker(&m_mutex);
    const QString sql = QStringLiteral("SELECT MIN(latitude), MAX(latitude), MIN(longitude), MAX(longitude) FROM assets "
                                       "WHERE is_deleted = 0 AND is_hidden = 0 "
                                       "AND latitude IS NOT NULL AND longitude IS NOT NULL")
        + sourceSql({}, QLatin1String("source_id"), hasSharedAlbumsSourceLocked()) + librarySql(library, QLatin1String(""));
    Read stmt(m_db, sql, m_readFailed);
    if (!stmt.next() || stmt.isNull(0))
        return std::nullopt;
    return GeoBounds{stmt.real(0), stmt.real(1), stmt.real(2), stmt.real(3)};
}

QVector<GeoAsset> CatalogDb::loadGeoAssets(Library library) const {
    QMutexLocker locker(&m_mutex);
    QVector<GeoAsset> out;
    const QString sql = QStringLiteral(
        "SELECT a.source_id, a.asset_id, COALESCE(m.filename, ''), a.media_kinds, "
        "       a.capture_epoch_ms, a.latitude, a.longitude, "
        "       a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments, "
        "       a.zone_name, a.local_day "
        "FROM assets a "
        "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
        "WHERE a.is_deleted = 0 AND a.is_hidden = 0 "
        "  AND a.latitude IS NOT NULL AND a.longitude IS NOT NULL")
        + sourceSql({}, QLatin1String("a.source_id"), hasSharedAlbumsSourceLocked()) + librarySql(library, QLatin1String("a."))
        + QStringLiteral(" ORDER BY a.capture_epoch_ms DESC, a.asset_id DESC;");
    Read stmt(m_db, sql, m_readFailed);
    while (stmt.next()) {
        GeoAsset g;
        g.sourceId = stmt.text(0);
        g.assetId = stmt.text(1);
        g.filename = stmt.text(2);
        g.captureEpochMs = stmt.integer(4);
        g.latitude = stmt.real(5);
        g.longitude = stmt.real(6);
        g.flags = coverFlags(stmt.integer(3)) | assetFlags(stmt, 7, 11);
        g.localDay = stmt.integer(12);
        out.push_back(std::move(g));
    }
    return out;
}

bool CatalogDb::setAssetLocation(const QString &sourceId, const QString &assetId, double latitude, double longitude) {
    QMutexLocker locker(&m_mutex);
    const char *sql = "UPDATE assets SET latitude = ?1, longitude = ?2 WHERE source_id = ?3 AND asset_id = ?4;";
    return SqlStatement(m_db, sql).bind(latitude, longitude, sourceId, assetId).run();
}

bool CatalogDb::recordCacheEntry(const QString &cacheKey, CacheTier tier,
                                 const QString &relPath, qint64 sizeBytes, qint64 nowEpochMs) {
    QMutexLocker locker(&m_mutex);
    const char *sql =
        "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
        "VALUES (?1, ?2, ?3, ?4, ?5) "
        "ON CONFLICT(cache_key, tier) DO UPDATE SET "
        "rel_path = excluded.rel_path, size_bytes = excluded.size_bytes, last_access_epoch_ms = excluded.last_access_epoch_ms;";
    return SqlStatement(m_db, sql).bind(cacheKey, cacheTierName(tier), relPath, sizeBytes, nowEpochMs).run();
}

bool CatalogDb::removeCacheEntry(const QString &cacheKey, CacheTier tier, const QString &expectedRelPath) {
    QMutexLocker locker(&m_mutex);
    return SqlStatement(m_db, "DELETE FROM cache_entries WHERE cache_key=?1 AND tier=?2 AND rel_path=?3;")
               .bind(cacheKey, cacheTierName(tier), expectedRelPath)
               .run()
        && sqlite3_changes(m_db) == 1;
}

bool CatalogDb::thumbnailInUse(const QString &cacheKey) const {
    QMutexLocker locker(&m_mutex);
    // A photo without a checksum goes by its source and id.
    const auto [sourceId, assetId] = splitCompositeKey(cacheKey);
    SqlStatement photo(m_db, "SELECT 1 FROM masters WHERE thumb_checksum = ?1 UNION ALL "
                             "SELECT 1 FROM assets WHERE edited_thumb_checksum = ?1 UNION ALL "
                             "SELECT 1 FROM assets WHERE source_id = ?2 AND asset_id = ?3 LIMIT 1;");
    photo.bind(cacheKey, sourceId, assetId).next();
    return !photo.done(); // also when unknown: callers delete what isn't
}

QString CatalogDb::lookupCacheRelPath(const QString &cacheKey, CacheTier tier, QString *error) const {
    QMutexLocker locker(&m_mutex);
    SqlStatement stmt(m_db, "SELECT rel_path FROM cache_entries WHERE cache_key = ?1 AND tier = ?2 LIMIT 1;", &m_cachePathStmt);
    if (stmt.bind(cacheKey, cacheTierName(tier)).next())
        return stmt.text(0);
    if (stmt.failed() && error)
        *error = stmt.error();
    return {};
}

CatalogDb::ViewerCacheRelPaths CatalogDb::lookupViewerCacheRelPaths(const QString &sourceId,
                                                                    const QString &assetId) const {
    QMutexLocker locker(&m_mutex);
    ViewerCacheRelPaths out;
    const char *sql =
        "SELECT "
        "  COALESCE(a.edited_checksum, ''),"
        "  COALESCE((SELECT rel_path FROM cache_entries WHERE tier = 'display' "
        "              AND a.edited_checksum != '' AND cache_key = a.edited_checksum LIMIT 1), ''),"
        "  COALESCE((SELECT rel_path FROM cache_entries WHERE tier = 'display' "
        "              AND cache_key = a.source_id || '|' || a.asset_id LIMIT 1), ''),"
        "  CASE WHEN a.has_adjustments != 0 THEN '' ELSE COALESCE(m.original_checksum, '') END,"
        "  CASE WHEN a.has_adjustments != 0 THEN '' ELSE COALESCE("
        "    (SELECT rel_path FROM cache_entries WHERE tier = 'original' "
        "       AND COALESCE(m.original_checksum, '') != '' AND cache_key = m.original_checksum LIMIT 1), '') END,"
        "  CASE WHEN a.has_adjustments != 0 THEN '' ELSE COALESCE("
        "    (SELECT rel_path FROM cache_entries WHERE tier = 'original' "
        "       AND cache_key = a.source_id || '|' || a.asset_id LIMIT 1), '') END "
        "FROM assets a "
        "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
        "WHERE a.source_id = ?1 AND a.asset_id = ?2 LIMIT 1;";
    SqlStatement stmt(m_db, sql, &m_viewerPathsStmt);
    stmt.bind(sourceId, assetId);
    if (stmt.next()) {
        out.displayChecksumKey = stmt.text(0);
        out.displayChecksumRelPath = stmt.text(1);
        out.displayCompositeRelPath = stmt.text(2);
        out.originalChecksumKey = stmt.text(3);
        out.originalChecksumRelPath = stmt.text(4);
        out.originalCompositeRelPath = stmt.text(5);
    }
    return out;
}

bool CatalogDb::hasCacheEntry(const QString &cacheKey, CacheTier tier) const {
    QMutexLocker locker(&m_mutex);
    const char *sql = "SELECT 1 FROM cache_entries WHERE cache_key = ?1 AND tier = ?2 LIMIT 1;";
    return SqlStatement(m_db, sql).bind(cacheKey, cacheTierName(tier)).next();
}

bool CatalogDb::touchCacheEntry(const QString &cacheKey, CacheTier tier, qint64 nowEpochMs, int waitMs) {
    QMutexLocker locker(&m_mutex);
    const BusyTimeoutScope wait(m_db, waitMs);
    const char *sql = "UPDATE cache_entries SET last_access_epoch_ms = MAX(last_access_epoch_ms, ?1) WHERE cache_key = ?2 AND tier = ?3;";
    return SqlStatement(m_db, sql).bind(nowEpochMs, cacheKey, cacheTierName(tier)).run();
}

qint64 CatalogDb::tierTotalBytes(CacheTier tier) const {
    return tierTotalBytes(QVector<CacheTier>{tier});
}

qint64 CatalogDb::tierTotalBytes(const QVector<CacheTier> &tiers) const {
    QMutexLocker locker(&m_mutex);
    return SqlStatement(m_db, QStringLiteral("SELECT SUM(size_bytes) FROM cache_entries WHERE ") + tierIn(tiers)).number();
}

QStringList CatalogDb::evictTiersOverBudget(const QVector<CacheTier> &tiers, qint64 budgetBytes,
                                            const QString &excludeKey,
                                            std::optional<CacheTier> excludeTier, const QSet<QString> &keep) {
    QMutexLocker locker(&m_mutex);
    QStringList evicted;
    if (!m_db || tiers.isEmpty() || budgetBytes < 0)
        return evicted;
    {
        // Eviction runs again after the next download; don't hold the connection (and
        // every lookup queued on it) for seconds while chitra-sync writes.
        const BusyTimeoutScope shortWait(m_db, kEvictLockWaitMs);
        if (!execSql("BEGIN IMMEDIATE;"))
            return evicted;
    }

    qint64 total = SqlStatement(m_db, QStringLiteral("SELECT SUM(size_bytes) FROM cache_entries WHERE ") + tierIn(tiers)).number();
    struct Victim {
        QString key;
        QString tier;
        QString relPath;
    };
    QVector<Victim> victims;
    if (total > budgetBytes) {
        const QString excludeTierName = excludeTier ? cacheTierName(*excludeTier) : QString();
        SqlStatement oldest(m_db, QStringLiteral("SELECT cache_key, tier, rel_path, size_bytes FROM cache_entries "
                                                 "WHERE %1 ORDER BY last_access_epoch_ms ASC, cache_key ASC;").arg(tierIn(tiers)));
        while (total > budgetBytes && oldest.next()) {
            Victim v{oldest.text(0), oldest.text(1), oldest.text(2)};
            if ((!excludeKey.isEmpty() && v.key == excludeKey && (!excludeTier || v.tier == excludeTierName))
                || keep.contains(v.relPath))
                continue;
            total -= oldest.integer(3);
            victims.push_back(std::move(v));
        }
    }
    {
        SqlStatement remove(m_db, "DELETE FROM cache_entries WHERE cache_key = ?1 AND tier = ?2;");
        for (const Victim &v : std::as_const(victims)) {
            remove.again();
            if (remove.bind(v.key, v.tier).run())
                evicted << v.relPath;
        }
    }
    execSql("COMMIT;");
    return evicted;
}

QStringList CatalogDb::clearTiers(const QVector<CacheTier> &tiers) {
    QMutexLocker locker(&m_mutex);
    QStringList removed;
    if (!m_db || tiers.isEmpty() || !execSql("BEGIN IMMEDIATE;"))
        return removed;
    SqlStatement paths(m_db, QStringLiteral("SELECT rel_path FROM cache_entries WHERE ") + tierIn(tiers));
    while (paths.next())
        removed << paths.text(0);
    const bool ok = paths.done() && SqlStatement(m_db, QStringLiteral("DELETE FROM cache_entries WHERE ") + tierIn(tiers)).run();
    execSql(ok ? "COMMIT;" : "ROLLBACK;");
    return ok ? removed : QStringList();
}

} // namespace chitra
