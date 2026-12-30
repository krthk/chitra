#include "catalogdb.h"

#include "heropicker.h"
#include "indexafterclose.h"
#include "processlock.h"
#include "singleinstance.h"
#include "syncserver.h"

#include <QDBusConnection>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#include <sqlite3.h>

#include <memory>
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

// The photos' keys as json_each() reads them: [["source_id","asset_id"],...]. Written directly, so that a search's read
// of 174,000 photos spends 7 ms on it rather than 100 with QJsonDocument (#864), and nothing is kept between reads.
std::string keysJson(const PhotoKeys &keys) {
    std::string out;
    out.reserve(size_t(keys.size()) * 48 + 2);
    const auto quoted = [&out](std::string_view text) {
        out += '"';
        for (const char c : text) {
            if (c == '"' || c == '\\') {
                out += '\\';
                out += c;
            } else if (static_cast<unsigned char>(c) < 0x20) {
                static constexpr char hex[] = "0123456789abcdef";
                out += "\\u00";
                out += hex[c >> 4];
                out += hex[c & 15];
            } else {
                out += c;
            }
        }
        out += '"';
    };
    out += '[';
    for (qsizetype at = 0; at < keys.size(); ++at) {
        out += at == 0 ? "[" : ",[";
        quoted(keys.source(at));
        out += ',';
        quoted(keys.id(at));
        out += ']';
    }
    out += ']';
    return out;
}

QString columnText(sqlite3_stmt *stmt, int col) {
    const unsigned char *text = sqlite3_column_text(stmt, col);
    return text ? QString::fromUtf8(reinterpret_cast<const char *>(text)) : QString();
}

// The sources a library view leaves out: Shared Albums.
constexpr QLatin1String kSharedSources("SELECT s.source_id FROM sources s WHERE s.kind = 'icloud_shared'");

// Leaves out assets of kind='icloud_shared' row by row (only when such a source exists).
// For statements that read every row anyway, or whose index holds source_id; library
// counts use libraryCountSql instead.
QString excludeNonLibrarySql(QLatin1String sourceIdColumn, bool hasSharedAlbums) {
    if (!hasSharedAlbums)
        return QString();
    return QStringLiteral(" AND %1 NOT IN (%2)").arg(sourceIdColumn, kSharedSources);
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
// deleted ones iCloud still holds. Hidden photos stay out of both: no view shows them yet. prefix is the assets table alias ("a." or empty).
QString visibleSql(const CatalogFilter &filter, QLatin1String prefix) {
    if (filter.deletedOnly)
        return QStringLiteral("%1in_recently_deleted != 0 AND %1is_deleted = 1 AND %1is_hidden = 0").arg(prefix);
    return QStringLiteral("%1is_deleted = 0 AND %1is_hidden = 0").arg(prefix);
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

// Ends one use of a kept statement. Left on its row it would hold its WAL snapshot open, and
// chitra-sync's checkpoints with it.
struct ResetStatement {
    void operator()(sqlite3_stmt *stmt) const {
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
    }
};
using StatementUse = std::unique_ptr<sqlite3_stmt, ResetStatement>;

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

    quint8 flags = FlagNone;
    if (sqlite3_column_int(stmt, 13) != 0) flags |= FlagFavorite;
    const QString itemType = columnText(stmt, 14);
    if (itemType == QLatin1String("video")) flags |= FlagVideo;
    if (sqlite3_column_int(stmt, 15) != 0) flags |= FlagLivePhoto;
    if (sqlite3_column_int(stmt, 16) != 0) flags |= FlagEdited;
    if (a.zoneName.startsWith(QLatin1String("SharedSync"))) flags |= FlagShared;
    a.flags = flags;
    if (flags & FlagVideo)
        a.durationSec = durationSecFromMs(sqlite3_column_int64(stmt, 17));
    return a;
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
        if (errorOut)
            *errorOut = QString::fromUtf8(m_db ? sqlite3_errmsg(m_db) : "sqlite3_open_v2 failed");
        if (m_db) {
            sqlite3_close(m_db);
            m_db = nullptr;
        }
        return false;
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

bool CatalogDb::openExisting(QString *errorOut) {
    QMutexLocker locker(&m_mutex);
    if (m_db)
        return true;
    const auto fail = [&](const QString &message) {
        if (errorOut)
            *errorOut = message;
        sqlite3_close(m_db);
        m_db = nullptr;
        return false;
    };
    if (!QFileInfo(m_dbPath).isFile())
        return fail(QStringLiteral("no photo library at %1").arg(m_dbPath));
    if (sqlite3_open_v2(m_dbPath.toUtf8().constData(), &m_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr)
        != SQLITE_OK)
        return fail(QStringLiteral("cannot open %1: %2")
                        .arg(m_dbPath, QString::fromUtf8(m_db ? sqlite3_errmsg(m_db) : "out of memory")));
    sqlite3_busy_timeout(m_db, kBusyTimeoutMs);

    QString loadErr;
    const QVector<MigrationStep> steps = SchemaMigrations::load(m_migrationsDir, &loadErr);
    if (steps.isEmpty())
        return fail(QStringLiteral("cannot read the schema: %1").arg(loadErr));
    bool ok = false;
    const int version = SchemaMigrations::userVersion(m_db, &ok);
    if (!ok)
        return fail(QStringLiteral("cannot read %1: %2").arg(m_dbPath, QString::fromUtf8(sqlite3_errmsg(m_db))));
    if (version != steps.last().version)
        return fail(QStringLiteral("photo library schema %1 does not match expected %2")
                        .arg(version)
                        .arg(steps.last().version));
    if (!execSql("PRAGMA synchronous = NORMAL;", errorOut)
        || !execSql("PRAGMA foreign_keys = ON;", errorOut)) {
        sqlite3_close(m_db);
        m_db = nullptr;
        return false;
    }
    return true;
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
    const auto fail = [&](const QString &message) {
        if (errorOut)
            *errorOut = message;
        sqlite3_close(m_db);
        m_db = nullptr;
        return false;
    };
    if (!QFileInfo(m_dbPath).isFile())
        return fail(QStringLiteral("no photo library at %1. Open Chitra and sign in first.").arg(m_dbPath));
    if (sqlite3_open_v2(m_dbPath.toUtf8().constData(), &m_db, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, nullptr)
        != SQLITE_OK)
        return fail(QStringLiteral("cannot open %1: %2")
                        .arg(m_dbPath, QString::fromUtf8(m_db ? sqlite3_errmsg(m_db) : "out of memory")));
    sqlite3_busy_timeout(m_db, kBusyTimeoutMs);

    QString loadErr;
    const QVector<MigrationStep> steps = SchemaMigrations::load(m_migrationsDir, &loadErr);
    if (steps.isEmpty())
        return fail(QStringLiteral("cannot read the schema: %1").arg(loadErr));
    bool ok = false;
    const int version = SchemaMigrations::userVersion(m_db, &ok);
    if (!ok)
        return fail(QStringLiteral("cannot read %1: %2").arg(m_dbPath, QString::fromUtf8(sqlite3_errmsg(m_db))));
    if (version > steps.last().version)
        return fail(QStringLiteral("the photo library was made by a newer version of Chitra (schema %1; this "
                                   "version supports up to %2). Update Chitra.")
                        .arg(version)
                        .arg(steps.last().version));
    if (version == steps.last().version) {
        if (atWork) {
            m_migration = MigrationOutcome();
            m_migration.status = MigrationOutcome::Status::UpToDate;
            m_migration.fromVersion = m_migration.toVersion = version;
        }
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
            m_migration = MigrationOutcome();
            m_migration.status = MigrationOutcome::Status::UpToDate;
            m_migration.fromVersion = m_migration.toVersion = steps.last().version;
            return true;
        }
        m_migration = MigrationOutcome();
        m_migration.status = MigrationOutcome::Status::Busy;
        m_migration.fromVersion = version;
        m_migration.toVersion = steps.last().version;
        m_migration.error = busy;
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
    if (const QString why = migrateLocked(steps, loadErr, {}); !why.isEmpty()) {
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

// Null on an error, which sqlite3_errmsg() then describes.
sqlite3_stmt *CatalogDb::prepareKeptLocked(sqlite3_stmt *&kept, const char *sql) const {
    if (!kept)
        sqlite3_prepare_v3(m_db, sql, -1, SQLITE_PREPARE_PERSISTENT, &kept, nullptr);
    return kept;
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
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, "SELECT 1 FROM sources WHERE kind = 'icloud_shared' LIMIT 1;", -1, &stmt, nullptr)))
        return false;
    const bool found = (sqlite3_step(stmt) == SQLITE_ROW);
    readOkLocked(sqlite3_finalize(stmt));
    return found;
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

bool CatalogDb::setNewPhotosCutoff(const QString &sourceId, qint64 epochMs) {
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

QVector<SourceInfo> CatalogDb::listSources(bool withCounts) const {
    QMutexLocker locker(&m_mutex);
    QVector<SourceInfo> out;
    if (!m_db)
        return out;

    const char *sql = withCounts
        ? "SELECT s.source_id, s.kind, s.label, s.config_json, s.last_opened_epoch_ms, "
          "       (SELECT COUNT(*) FROM assets a WHERE a.source_id = s.source_id AND a.is_deleted = 0 AND a.is_hidden = 0) "
          "FROM sources s "
          "WHERE s.kind != 'icloud_shared' "
          "ORDER BY CASE s.kind WHEN 'icloud' THEN 0 ELSE 1 END, s.label COLLATE NOCASE;"
        : "SELECT s.source_id, s.kind, s.label, s.config_json, s.last_opened_epoch_ms, 0 "
          "FROM sources s "
          "WHERE s.kind != 'icloud_shared' "
          "ORDER BY CASE s.kind WHEN 'icloud' THEN 0 ELSE 1 END, s.label COLLATE NOCASE;";

    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr)))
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
    readOkLocked(sqlite3_finalize(stmt));
    return out;
}

QVector<LightAsset> CatalogDb::loadLightAssets(const QString &sourceFilter, bool favoritesOnly) const {
    QMutexLocker locker(&m_mutex);
    QVector<LightAsset> out;
    if (!m_db)
        return out;

    QString sql = QStringLiteral(
        "SELECT a.source_id, a.asset_id, a.zone_name, COALESCE(m.filename, ''), "
        "       a.capture_epoch_ms, a.tz_offset_sec, a.local_day, a.added_epoch_ms, "
        "       COALESCE(m.width, 0), COALESCE(m.height, 0), "
        "       COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum, ''), a.edited_checksum, COALESCE(m.original_checksum, ''), "
        "       a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments, "
        "       a.duration_ms "
        "FROM assets a "
        "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
        "WHERE a.is_deleted = 0 AND a.is_hidden = 0");

    const bool hasShared = hasSharedAlbumsSourceLocked();
    if (!sourceFilter.isEmpty())
        sql += QStringLiteral(" AND a.source_id = ?1");
    else
        sql += excludeNonLibrarySql(QLatin1String("a.source_id"), hasShared);
    if (favoritesOnly)
        sql += QStringLiteral(" AND a.is_favorite = 1");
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

bool CatalogDb::readOkLocked(int result) const {
    m_readFailed = m_readFailed || result != SQLITE_OK;
    return result == SQLITE_OK;
}

QVector<QPair<int, int>> CatalogDb::loadDayCounts(const CatalogFilter &filter) const {
    QMutexLocker locker(&m_mutex);
    QVector<QPair<int, int>> out;
    if (!m_db)
        return out;
    const Library library = filter.viewLibrary();
    QString sql;
    if (filter.isAlbum()) {
        sql = QStringLiteral(
            "SELECT a.local_day, COUNT(*) "
            "FROM album_assets aa "
            "CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id "
            "WHERE aa.source_id IN (?3, 'upload') AND aa.album_id = ?4 AND a.is_deleted = 0 AND a.is_hidden = 0%1 "
            "GROUP BY a.local_day ORDER BY a.local_day DESC;").arg(librarySql(library, QLatin1String("a.")));
    } else {
        const QString where = visibleSql(filter, QLatin1String("")) + viewFilterSql(filter, QLatin1String(""));
        if (filter.deletedOnly) // its partial index holds source_id, zone_name and only these rows
            sql = QStringLiteral("SELECT local_day, COUNT(*) FROM assets INDEXED BY idx_assets_recently_deleted "
                                 "WHERE %1%2%3 GROUP BY local_day")
                      .arg(where,
                           filter.sourceId.isEmpty()
                               ? excludeNonLibrarySql(QLatin1String("source_id"), hasSharedAlbumsSourceLocked())
                               : QStringLiteral(" AND source_id = ?1"),
                           librarySql(library, QLatin1String("")));
        else if (!filter.sourceId.isEmpty())
            sql = QStringLiteral("SELECT local_day, COUNT(*) FROM assets WHERE %1 AND source_id = ?1%2 GROUP BY local_day")
                      .arg(where, librarySql(library, QLatin1String("")));
        else
            sql = libraryCountSql(QStringLiteral("local_day"), QString(), where, hasSharedAlbumsSourceLocked(), library);
        sql += QStringLiteral(" ORDER BY local_day DESC;");
    }

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sqlUtf8.constData(), int(sqlUtf8.size()), &stmt, nullptr)))
        return out;
    const QByteArray srcUtf8 = filter.sourceId.toUtf8();
    const QByteArray albSrcUtf8 = filter.albumSourceId.toUtf8();
    const QByteArray albIdUtf8 = filter.albumId.toUtf8();
    if (filter.isAlbum()) {
        sqlite3_bind_text(stmt, 3, albSrcUtf8.constData(), int(albSrcUtf8.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, albIdUtf8.constData(), int(albIdUtf8.size()), SQLITE_TRANSIENT);
    } else if (!filter.sourceId.isEmpty()) {
        sqlite3_bind_text(stmt, 1, srcUtf8.constData(), int(srcUtf8.size()), SQLITE_TRANSIENT);
    }
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.push_back({sqlite3_column_int(stmt, 0), sqlite3_column_int(stmt, 1)});
    readOkLocked(sqlite3_finalize(stmt));
    return out;
}

qint64 CatalogDb::maxAssetRowid() const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return 0;
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, "SELECT COALESCE(MAX(rowid), 0) FROM assets;", -1, &stmt, nullptr)))
        return 0;
    qint64 out = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        out = sqlite3_column_int64(stmt, 0);
    readOkLocked(sqlite3_finalize(stmt));
    return out;
}

qint64 CatalogDb::revision() const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return 0;
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, "SELECT revision FROM catalog_revision;", -1, &stmt, nullptr)))
        return 0;
    qint64 out = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        out = sqlite3_column_int64(stmt, 0);
    readOkLocked(sqlite3_finalize(stmt));
    return out;
}

bool CatalogDb::streamGridAssets(const CatalogFilter &filter, qint64 afterRowid,
                                 const std::function<bool(const GridAssetRow &)> &sink) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;

    const Library library = filter.viewLibrary();
    // What the hero picker asks of the name (FlagScreenshotName, FlagPngName), so it reads no text.
    const QString nameFlags = QStringLiteral(
        "COALESCE(m.filename LIKE 'screenshot%' OR m.filename LIKE 'screen shot%' OR m.filename LIKE 'rpreplay%', 0), "
        "COALESCE(m.filename LIKE '%.png', 0)");
    QString sql = QStringLiteral(
        "SELECT a.source_id, a.asset_id, COALESCE(m.filename, ''), COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum, ''), "
        "       a.edited_checksum, "
        "       a.capture_epoch_ms, a.added_epoch_ms, a.local_day, COALESCE(m.width, 0), COALESCE(m.height, 0), "
        "       a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments, a.zone_name, "
        "       a.duration_ms, a.tz_offset_sec, %1 "
        "FROM assets a "
        "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id ").arg(nameFlags);
    if (filter.hits) {
        // Each photo found by primary key, as query::Catalog::match does.
        sql.replace(QLatin1String("FROM assets a "),
                    QLatin1String("FROM json_each(?5) r CROSS JOIN assets a ON a.source_id = json_extract(r.value, '$[0]') "
                                  "AND a.asset_id = json_extract(r.value, '$[1]') "));
        sql += QStringLiteral("WHERE a.is_deleted = 0 AND a.is_hidden = 0") + viewFilterSql(filter, QLatin1String("a."));
    } else if (filter.isAlbum()) {
        // Files waiting to upload into the album are members too, as 'upload' placeholders.
        // An album reads its memberships first and each asset by primary key; CROSS JOIN
        // keeps SQLite from walking the whole library index instead (see listAlbums).
        sql = QStringLiteral(
            "SELECT a.source_id, a.asset_id, COALESCE(m.filename, ''), COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum, ''), "
            "       a.edited_checksum, "
            "       a.capture_epoch_ms, a.added_epoch_ms, a.local_day, COALESCE(m.width, 0), COALESCE(m.height, 0), "
            "       a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments, a.zone_name, "
            "       a.duration_ms, a.tz_offset_sec, %1 "
            "FROM album_assets aa "
            "CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id "
            "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
            "WHERE aa.source_id IN (?3, 'upload') AND aa.album_id = ?4 AND a.is_deleted = 0 AND a.is_hidden = 0").arg(nameFlags);
        if (afterRowid >= 0)
            sql += QStringLiteral(" AND a.rowid > ?2");
    } else {
        const bool hasShared = hasSharedAlbumsSourceLocked();
        // A delta read walks the rowid range; the unary + keeps SQLite from scanning the
        // whole (is_deleted, is_hidden, ...) index instead.
        if (filter.deletedOnly) {
            // Its partial index holds only these rows; the planner would otherwise walk every
            // deleted row (all the photos ever removed) through idx_assets_active_sort.
            sql.replace(QLatin1String("FROM assets a "), QLatin1String("FROM assets a INDEXED BY idx_assets_recently_deleted "));
            sql += QStringLiteral("WHERE ") + visibleSql(filter, QLatin1String("a."))
                + (afterRowid >= 0 ? QStringLiteral(" AND a.rowid > ?2") : QString());
        } else if (afterRowid >= 0)
            sql += QStringLiteral("WHERE a.rowid > ?2 AND +a.is_deleted = 0 AND +a.is_hidden = 0");
        else
            sql += QStringLiteral("WHERE a.is_deleted = 0 AND a.is_hidden = 0");
        if (!filter.sourceId.isEmpty())
            sql += QStringLiteral(" AND a.source_id = ?1");
        else
            sql += excludeNonLibrarySql(QLatin1String("a.source_id"), hasShared);
        sql += viewFilterSql(filter, QLatin1String("a."));
    }
    sql += librarySql(library, QLatin1String("a."));
    sql += filter.hits && filter.hits->ranked
        ? QStringLiteral(" ORDER BY r.key;")
        : QStringLiteral(" ORDER BY a.local_day DESC, a.capture_epoch_ms DESC, a.asset_id DESC;");

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sqlUtf8.constData(), int(sqlUtf8.size()), &stmt, nullptr)))
        return false;
    const std::string hits = filter.hits ? keysJson(filter.hits->keys) : std::string();
    if (filter.hits)
        sqlite3_bind_text(stmt, 5, hits.data(), int(hits.size()), SQLITE_STATIC); // stmt is done with before hits is
    const QByteArray srcUtf8 = filter.sourceId.toUtf8();
    const QByteArray albSrcUtf8 = filter.albumSourceId.toUtf8();
    const QByteArray albIdUtf8 = filter.albumId.toUtf8();
    if (filter.isAlbum()) {
        sqlite3_bind_text(stmt, 3, albSrcUtf8.constData(), int(albSrcUtf8.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, albIdUtf8.constData(), int(albIdUtf8.size()), SQLITE_TRANSIENT);
    } else if (!filter.sourceId.isEmpty()) {
        sqlite3_bind_text(stmt, 1, srcUtf8.constData(), int(srcUtf8.size()), SQLITE_TRANSIENT);
    }
    if (afterRowid >= 0)
        sqlite3_bind_int64(stmt, 2, afterRowid);

    auto text = [stmt](int col) {
        const char *p = reinterpret_cast<const char *>(sqlite3_column_text(stmt, col));
        return p ? std::string_view(p, size_t(sqlite3_column_bytes(stmt, col))) : std::string_view();
    };
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        GridAssetRow row{{}, text(0), text(1), text(2), text(3), text(4)};
        GridAsset &g = row.asset;
        g.captureEpochMs = sqlite3_column_int64(stmt, 5);
        g.setAddedEpochMs(sqlite3_column_int64(stmt, 6));
        g.localDay = sqlite3_column_int(stmt, 7);
        g.setSize(sqlite3_column_int(stmt, 8), sqlite3_column_int(stmt, 9));
        // Same flag rules as rowToLightAsset.
        quint8 flags = FlagNone;
        if (sqlite3_column_int(stmt, 10) != 0) flags |= FlagFavorite;
        const std::string_view itemType = text(11);
        if (itemType == "video") flags |= FlagVideo;
        if (sqlite3_column_int(stmt, 12) != 0) flags |= FlagLivePhoto;
        if (sqlite3_column_int(stmt, 13) != 0) flags |= FlagEdited;
        if (text(14).substr(0, 10) == "SharedSync") flags |= FlagShared;
        if (sqlite3_column_int(stmt, 17) != 0) flags |= FlagScreenshotName;
        if (sqlite3_column_int(stmt, 18) != 0) flags |= FlagPngName;
        g.flags = flags;
        if (flags & FlagVideo)
            g.durationSec = durationSecFromMs(sqlite3_column_int64(stmt, 15));
        g.setTzOffsetSec(sqlite3_column_int(stmt, 16));
        if (!sink(row)) {
            rc = SQLITE_DONE;
            break;
        }
    }
    readOkLocked(sqlite3_finalize(stmt));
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
        "       COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum, ''), a.edited_checksum, COALESCE(m.original_checksum, ''), "
        "       a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments, "
        "       a.duration_ms "
        "FROM assets a "
        "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
        "WHERE a.source_id = ?1 AND a.asset_id = ?2 LIMIT 1;";

    sqlite3_stmt *stmt = prepareKeptLocked(m_assetStmt, sql);
    if (!stmt)
        return std::nullopt;
    const StatementUse use(stmt);

    const QByteArray s = sourceId.toUtf8();
    const QByteArray a = assetId.toUtf8();
    sqlite3_bind_text(stmt, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, a.constData(), a.size(), SQLITE_TRANSIENT);

    std::optional<LightAsset> result;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        result = rowToLightAsset(stmt);
    return result;
}

bool CatalogDb::mayLeaveApp(const QString &sourceId, const QString &assetId) const {
    QMutexLocker locker(&m_mutex);
    sqlite3_stmt *stmt = nullptr;
    if (!m_db || sqlite3_prepare_v2(m_db,
                                    "SELECT 1 FROM assets a JOIN sources s ON s.source_id = a.source_id "
                                    "WHERE a.source_id = ?1 AND a.asset_id = ?2 AND a.is_deleted = 0 AND a.is_hidden = 0 "
                                    "AND s.kind IN ('icloud', 'icloud_shared') AND NOT EXISTS "
                                    "(SELECT 1 FROM pending_deletions WHERE source_id = ?1 AND asset_id = ?2);",
                                    -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const QByteArray s = sourceId.toUtf8(), a = assetId.toUtf8();
    sqlite3_bind_text(stmt, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, a.constData(), a.size(), SQLITE_TRANSIENT);
    const bool allowed = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return allowed;
}

QVector<CatalogDb::AlbumCandidate> CatalogDb::albumCandidates(const QStringList &assetIds) const {
    QVector<AlbumCandidate> found;
    found.reserve(assetIds.size());
    for (const QString &assetId : assetIds) {
        // Hidden and deleted photos look like unknown ones, as everywhere on the command line.
        AlbumCandidate candidate{assetId, {}, QStringLiteral("no photo with this id")};
        if (mayLeaveApp(QStringLiteral("icloud"), assetId)) {
            QMutexLocker locker(&m_mutex);
            sqlite3_stmt *stmt = nullptr;
            if (m_db && sqlite3_prepare_v2(m_db,
                                           "SELECT a.zone_name, m.filename FROM assets a LEFT JOIN masters m "
                                           "ON m.source_id = a.source_id AND m.master_id = a.master_id "
                                           "WHERE a.source_id = 'icloud' AND a.asset_id = ?1;",
                                           -1, &stmt, nullptr) == SQLITE_OK) {
                const QByteArray id = assetId.toUtf8();
                sqlite3_bind_text(stmt, 1, id.constData(), id.size(), SQLITE_TRANSIENT);
                if (sqlite3_step(stmt) == SQLITE_ROW) {
                    const auto text = [stmt](int column) {
                        return QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, column)));
                    };
                    candidate.filename = text(1);
                    // The Personal and the Shared Library, as the sidecar's album_candidates.
                    const QString zone = text(0);
                    candidate.problem = zone == QLatin1String("PrimarySync") || zone.startsWith(QLatin1String("SharedSync"))
                        ? QString()
                        : QStringLiteral("not in the Personal or the Shared Library");
                }
            }
            sqlite3_finalize(stmt);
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
        sqlite3_stmt *stmt = nullptr;
        if (m_db && sqlite3_prepare_v2(m_db,
                                       "SELECT asset_id FROM album_assets "
                                       "WHERE source_id = 'icloud_shared' AND album_id = ?1 AND can_remove = 1;",
                                       -1, &stmt, nullptr) == SQLITE_OK) {
            const QByteArray id = albumId.toUtf8();
            sqlite3_bind_text(stmt, 1, id.constData(), id.size(), SQLITE_TRANSIENT);
            while (sqlite3_step(stmt) == SQLITE_ROW)
                removable.insert(QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0))));
        }
        sqlite3_finalize(stmt);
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
    if (!m_db || !ok)
        return {};
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT path FROM upload_queue WHERE upload_id = ?1;", -1, &stmt, nullptr) != SQLITE_OK)
        return {};
    sqlite3_bind_int64(stmt, 1, uploadId);
    QString path;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        path = QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
    sqlite3_finalize(stmt);
    return path;
}

QVector<std::tuple<qint64, QString, QString, QString>> CatalogDb::pendingUploads() const {
    QMutexLocker locker(&m_mutex);
    QVector<std::tuple<qint64, QString, QString, QString>> out;
    sqlite3_stmt *stmt = nullptr;
    if (!m_db || sqlite3_prepare_v2(m_db, "SELECT upload_id, path, state, error_code FROM upload_queue ORDER BY upload_id;",
                                    -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    const auto text = [stmt](int col) { return QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, col))); };
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.push_back({sqlite3_column_int64(stmt, 0), text(1), text(2), text(3)});
    sqlite3_finalize(stmt);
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
    if (!m_db)
        return 0;

    const QString &sourceFilter = filter.sourceId;
    // The sidebar counts Recently Added and Edited on every catalog update; their partial
    // indexes (migration 009) read only matching rows, but the planner prefers the
    // is_deleted/is_hidden equality on idx_assets_active_sort unless told.
    QString hint;
    if (filter.addedSinceMs > 0)
        hint = QStringLiteral(" INDEXED BY idx_assets_added");
    else if (filter.editedOnly)
        hint = QStringLiteral(" INDEXED BY idx_assets_edited");
    const QString where = visibleSql(filter, QLatin1String("")) + viewFilterSql(filter, QLatin1String(""));
    const Library library = filter.viewLibrary();
    QString sql;
    if (filter.deletedOnly) { // its partial index holds source_id, zone_name and only these rows
        sql = QStringLiteral("SELECT COUNT(*) FROM assets INDEXED BY idx_assets_recently_deleted WHERE %1").arg(where)
            + (sourceFilter.isEmpty()
                   ? excludeNonLibrarySql(QLatin1String("assets.source_id"), hasSharedAlbumsSourceLocked())
                   : QStringLiteral(" AND source_id = ?1"))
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
            + excludeNonLibrarySql(QLatin1String("assets.source_id"), hasSharedAlbumsSourceLocked());
    } else {
        sql = libraryCountSql(QString(), hint, where, hasSharedAlbumsSourceLocked(), library);
    }
    sql += QLatin1Char(';');

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sqlUtf8.constData(), sqlUtf8.size(), &stmt, nullptr)))
        return 0;

    const QByteArray srcUtf8 = sourceFilter.toUtf8();
    if (!sourceFilter.isEmpty())
        sqlite3_bind_text(stmt, 1, srcUtf8.constData(), srcUtf8.size(), SQLITE_TRANSIENT);

    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = sqlite3_column_int(stmt, 0);
    readOkLocked(sqlite3_finalize(stmt));
    return count;
}

QHash<QString, qint64> CatalogDb::loadDeletedExpiry() const {
    QMutexLocker locker(&m_mutex);
    QHash<QString, qint64> out;
    sqlite3_stmt *stmt = nullptr;
    if (!m_db || !readOkLocked(sqlite3_prepare_v2(m_db,
            "SELECT source_id, asset_id, expunge_epoch_ms FROM assets INDEXED BY idx_assets_recently_deleted "
            "WHERE in_recently_deleted != 0 AND is_deleted = 1 AND is_hidden = 0 AND expunge_epoch_ms > 0;",
            -1, &stmt, nullptr)))
        return out;
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.insert(columnText(stmt, 0) + QLatin1Char('|') + columnText(stmt, 1), sqlite3_column_int64(stmt, 2));
    readOkLocked(sqlite3_finalize(stmt));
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

QVector<NamedPerson> CatalogDb::loadNamedPeople() const {
    QMutexLocker locker(&m_mutex);
    QVector<NamedPerson> out;
    sqlite3_stmt *stmt = nullptr;
    if (!m_db || !readOkLocked(sqlite3_prepare_v2(m_db,
            "SELECT person_id, CASE WHEN full_name <> '' THEN full_name ELSE display_name END, merge_target, "
            "detection_type FROM people WHERE source_id = 'icloud';", -1, &stmt, nullptr)))
        return out;
    QHash<QString, QString> targets;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        NamedPerson person{columnText(stmt, 0), columnText(stmt, 1), {}, {}, sqlite3_column_int(stmt, 3) == 3};
        targets.insert(person.id, columnText(stmt, 2));
        if (!person.name.isEmpty())
            out.append(std::move(person));
    }
    readOkLocked(sqlite3_finalize(stmt));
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
            if (const QString into = mergedInto(targets, it.key()); into != it.key())
                sources[into] << it.key();
        }
    }
    if (!readOkLocked(sqlite3_prepare_v2(m_db,
            "SELECT crop_id, checksum FROM face_crops WHERE source_id = 'icloud' AND person_id = ?1 "
            "AND cached = 1 ORDER BY crop_id LIMIT 1;", -1, &stmt, nullptr)))
        return out;
    for (NamedPerson &person : out) {
        QStringList from = sources.value(person.id);
        from.sort();
        from.prepend(person.id);
        for (const QString &id : std::as_const(from)) {
            const QByteArray bound = id.toUtf8();
            sqlite3_bind_text(stmt, 1, bound.constData(), int(bound.size()), SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                person.crop = columnText(stmt, 0);
                person.cropVersion = columnText(stmt, 1);
            }
            readOkLocked(sqlite3_reset(stmt));
            if (!person.crop.isEmpty())
                break;
        }
    }
    readOkLocked(sqlite3_finalize(stmt));
    return out;
}

int CatalogDb::countAlbumAssets(const CatalogFilter &filter) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return 0;
    const QByteArray sql = (QStringLiteral(
        "SELECT COUNT(*) FROM album_assets aa "
        "CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id "
        "WHERE aa.source_id IN (?1, 'upload') AND aa.album_id = ?2 AND a.is_deleted = 0 AND a.is_hidden = 0")
        + librarySql(filter.viewLibrary(), QLatin1String("a."))).toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sql.constData(), int(sql.size()), &stmt, nullptr)))
        return 0;
    const QByteArray s = filter.albumSourceId.toUtf8();
    const QByteArray a = filter.albumId.toUtf8();
    sqlite3_bind_text(stmt, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, a.constData(), a.size(), SQLITE_TRANSIENT);
    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = sqlite3_column_int(stmt, 0);
    readOkLocked(sqlite3_finalize(stmt));
    return count;
}

int CatalogDb::countNewSince(const QString &sourceFilter, qint64 sinceEpochMs, qint64 *newestAddedMs,
                             Library library) const {
    if (newestAddedMs)
        *newestAddedMs = 0;
    if (sinceEpochMs <= 0)
        return 0;
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return 0;

    const bool hasShared = hasSharedAlbumsSourceLocked();
    // Runs on every catalog update: idx_assets_added (migration 009) reads only the new rows.
    QString sql = QStringLiteral(
        "SELECT COUNT(*), MAX(added_epoch_ms) FROM assets INDEXED BY idx_assets_added "
        "WHERE is_deleted = 0 AND is_hidden = 0 AND added_epoch_ms > ?1");
    if (!sourceFilter.isEmpty())
        sql += QStringLiteral(" AND source_id = ?2");
    else
        sql += excludeNonLibrarySql(QLatin1String("assets.source_id"), hasShared);
    sql += librarySql(library, QLatin1String(""));
    sql += QLatin1Char(';');

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sqlUtf8.constData(), sqlUtf8.size(), &stmt, nullptr)))
        return 0;

    sqlite3_bind_int64(stmt, 1, sinceEpochMs);
    const QByteArray srcUtf8 = sourceFilter.toUtf8();
    if (!sourceFilter.isEmpty())
        sqlite3_bind_text(stmt, 2, srcUtf8.constData(), srcUtf8.size(), SQLITE_TRANSIENT);

    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        count = sqlite3_column_int(stmt, 0);
        if (newestAddedMs)
            *newestAddedMs = sqlite3_column_int64(stmt, 1);
    }
    readOkLocked(sqlite3_finalize(stmt));
    return count;
}

bool CatalogDb::hasSharedLibrary() const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;
    const QByteArray sql = (QStringLiteral("SELECT 1 FROM assets INDEXED BY idx_assets_shared_library "
                                           "WHERE is_deleted = 0 AND is_hidden = 0")
                            + librarySql(Library::Shared, QLatin1String("")) + QStringLiteral(" LIMIT 1;")).toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sql.constData(), int(sql.size()), &stmt, nullptr)))
        return false;
    const bool found = sqlite3_step(stmt) == SQLITE_ROW;
    readOkLocked(sqlite3_finalize(stmt));
    return found;
}

QVector<AlbumInfo> CatalogDb::listAlbums(const QString &sourceFilter, Library library,
                                         QString *error) const {
    QMutexLocker locker(&m_mutex);
    QVector<AlbumInfo> out;
    if (!m_db)
        return out;

    // One pass over album_assets for every album's live count and newest activity.
    // CROSS JOIN pins the join order: walk the memberships and look each asset up by
    // primary key. Left to itself (no ANALYZE stats) SQLite walked every library asset
    // per album instead, taking hundreds of ms on large multi-album libraries (#perf).
    QString sql = QStringLiteral(
        "SELECT al.source_id, al.album_id, al.zone_name, al.kind, al.title, al.parent_id, "
        "       al.position, al.sort_ascending, al.cover_asset_id, "
        "       CASE WHEN al.kind = 'folder' THEN 0 ELSE COALESCE(c.n, 0) END, "
        "       CASE WHEN al.kind = 'folder' THEN 0 ELSE COALESCE(c.last_ms, 0) END, "
        "       al.updated_epoch_ms, al.can_post "
        "FROM albums al "
        "LEFT JOIN (SELECT aa.source_id, aa.album_id, COUNT(*) AS n, "
        "                  MAX(CASE WHEN aa.added_epoch_ms > a.capture_epoch_ms "
        "                           THEN aa.added_epoch_ms ELSE a.capture_epoch_ms END) AS last_ms "
        "           FROM album_assets aa "
        "           CROSS JOIN assets a ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id "
        "           WHERE a.is_deleted = 0 AND a.is_hidden = 0%1 "
        "           GROUP BY aa.source_id, aa.album_id) c "
        "       ON c.source_id = al.source_id AND c.album_id = al.album_id "
        "WHERE al.is_deleted = 0")
        .arg(library == Library::Both ? QString() // Shared Albums belong to neither library
             : QStringLiteral(" AND (aa.source_id = 'icloud_shared' OR (1%1))").arg(librarySql(library, QLatin1String("a."))));
    if (!sourceFilter.isEmpty())
        sql += QStringLiteral(" AND al.source_id = ?1");
    sql += QStringLiteral(" ORDER BY al.parent_id, al.position, al.title COLLATE NOCASE;");

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sqlUtf8.constData(), int(sqlUtf8.size()), &stmt, nullptr))) {
        if (error)
            *error = QString::fromUtf8(sqlite3_errmsg(m_db));
        return out;
    }
    const QByteArray srcUtf8 = sourceFilter.toUtf8();
    if (!sourceFilter.isEmpty())
        sqlite3_bind_text(stmt, 1, srcUtf8.constData(), int(srcUtf8.size()), SQLITE_TRANSIENT);

    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        AlbumInfo a;
        a.sourceId = columnText(stmt, 0);
        a.albumId = columnText(stmt, 1);
        a.zoneName = columnText(stmt, 2);
        a.kind = columnText(stmt, 3);
        a.title = columnText(stmt, 4);
        a.parentId = columnText(stmt, 5);
        a.position = sqlite3_column_int(stmt, 6);
        a.sortAscending = sqlite3_column_int(stmt, 7) != 0;
        a.coverAssetId = columnText(stmt, 8);
        a.itemCount = sqlite3_column_int(stmt, 9);
        a.lastUpdatedEpochMs = sqlite3_column_int64(stmt, 10);
        a.remoteUpdatedEpochMs = sqlite3_column_int64(stmt, 11);
        a.lastUpdatedEpochMs = qMax(a.lastUpdatedEpochMs, a.remoteUpdatedEpochMs);
        a.canPost = sqlite3_column_int(stmt, 12) != 0;
        out.push_back(std::move(a));
    }
    if (rc != SQLITE_DONE && error)
        *error = QString::fromUtf8(sqlite3_errmsg(m_db));
    readOkLocked(sqlite3_finalize(stmt));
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
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const QByteArray s = album.sourceId.toUtf8();
    const QByteArray id = album.albumId.toUtf8();
    const QByteArray zn = album.zoneName.toUtf8();
    const QByteArray kind = album.kind.isEmpty() ? QByteArray("album") : album.kind.toUtf8();
    const QByteArray title = album.title.toUtf8();
    const QByteArray parent = album.parentId.toUtf8();
    const QByteArray cover = album.coverAssetId.toUtf8();
    sqlite3_bind_text(stmt, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, id.constData(), id.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, zn.constData(), zn.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, kind.constData(), kind.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, title.constData(), title.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, parent.constData(), parent.size(), SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 7, album.position);
    sqlite3_bind_int(stmt, 8, album.sortAscending ? 1 : 0);
    sqlite3_bind_text(stmt, 9, cover.constData(), cover.size(), SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 10, album.itemCount);
    sqlite3_bind_int64(stmt, 11, album.remoteUpdatedEpochMs);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
    return ok;
}

bool CatalogDb::replaceAlbumAssets(const QString &sourceId, const QString &albumId, const QStringList &assetIds) {
    QMutexLocker locker(&m_mutex);
    if (!m_db || albumId.isEmpty())
        return false;
    if (!execSql("BEGIN IMMEDIATE;"))
        return false;
    const QByteArray s = sourceId.toUtf8();
    const QByteArray aid = albumId.toUtf8();
    bool ok = true;
    {
        sqlite3_stmt *del = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM album_assets WHERE source_id = ?1 AND album_id = ?2;", -1, &del, nullptr) != SQLITE_OK) {
            execSql("ROLLBACK;");
            return false;
        }
        sqlite3_bind_text(del, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
        sqlite3_bind_text(del, 2, aid.constData(), aid.size(), SQLITE_TRANSIENT);
        ok = sqlite3_step(del) == SQLITE_DONE;
        sqlite3_finalize(del);
    }
    if (ok && !assetIds.isEmpty()) {
        sqlite3_stmt *ins = nullptr;
        if (sqlite3_prepare_v2(
                m_db,
                "INSERT OR REPLACE INTO album_assets (source_id, album_id, asset_id, position, is_key_asset) "
                "VALUES (?1, ?2, ?3, ?4, ?5);",
                -1, &ins, nullptr) != SQLITE_OK) {
            execSql("ROLLBACK;");
            return false;
        }
        for (int i = 0; i < assetIds.size(); ++i) {
            const QByteArray item = assetIds.at(i).toUtf8();
            sqlite3_reset(ins);
            sqlite3_bind_text(ins, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 2, aid.constData(), aid.size(), SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 3, item.constData(), item.size(), SQLITE_TRANSIENT);
            sqlite3_bind_int(ins, 4, i);
            sqlite3_bind_int(ins, 5, i == 0 ? 1 : 0);
            if (sqlite3_step(ins) != SQLITE_DONE) {
                ok = false;
                break;
            }
        }
        sqlite3_finalize(ins);
    }
    if (ok) {
        sqlite3_stmt *upd = nullptr;
        if (sqlite3_prepare_v2(
                m_db,
                "UPDATE albums SET item_count = ?1, "
                "cover_asset_id = CASE WHEN cover_asset_id = '' THEN ?2 ELSE cover_asset_id END "
                "WHERE source_id = ?3 AND album_id = ?4;",
                -1, &upd, nullptr) == SQLITE_OK) {
            const QByteArray first = assetIds.isEmpty() ? QByteArray() : assetIds.first().toUtf8();
            sqlite3_bind_int(upd, 1, int(assetIds.size()));
            sqlite3_bind_text(upd, 2, first.constData(), first.size(), SQLITE_TRANSIENT);
            sqlite3_bind_text(upd, 3, s.constData(), s.size(), SQLITE_TRANSIENT);
            sqlite3_bind_text(upd, 4, aid.constData(), aid.size(), SQLITE_TRANSIENT);
            ok = sqlite3_step(upd) == SQLITE_DONE;
            sqlite3_finalize(upd);
        }
    }
    execSql(ok ? "COMMIT;" : "ROLLBACK;");
    return ok;
}

QVector<int> CatalogDb::countMediaKinds(Library library) const {
    QMutexLocker locker(&m_mutex);
    QVector<int> out(kMediaKindCount, 0);
    if (!m_db)
        return out;
    // Runs on every catalog update, so it reads idx_assets_media_kinds (migration 008), which
    // holds only visible photos with a kind; the planner won't pick a partial index for it.
    // A library has a handful of kind combinations, so the bits are summed here.
    const QString sql = libraryCountSql(QStringLiteral("media_kinds"), QStringLiteral(" INDEXED BY idx_assets_media_kinds"),
                                        QStringLiteral("media_kinds != 0 AND is_deleted = 0 AND is_hidden = 0"),
                                        hasSharedAlbumsSourceLocked(), library)
        + QLatin1Char(';');
    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sqlUtf8.constData(), int(sqlUtf8.size()), &stmt, nullptr)))
        return out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const int kinds = sqlite3_column_int(stmt, 0);
        const int count = sqlite3_column_int(stmt, 1);
        for (int i = 0; i < kMediaKindCount; ++i) {
            if (kinds & (1 << i))
                out[i] += count;
        }
    }
    readOkLocked(sqlite3_finalize(stmt));
    return out;
}

int CatalogDb::countGeoAssets(Library library) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return 0;
    const QString sql = libraryCountSql(QString(), QString(),
                                        QStringLiteral("is_deleted = 0 AND is_hidden = 0 "
                                                       "AND latitude IS NOT NULL AND longitude IS NOT NULL"),
                                        hasSharedAlbumsSourceLocked(), library)
        + QLatin1Char(';');
    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sqlUtf8.constData(), int(sqlUtf8.size()), &stmt, nullptr)))
        return 0;
    int count = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW)
        count = sqlite3_column_int(stmt, 0);
    readOkLocked(sqlite3_finalize(stmt));
    return count;
}

CatalogDb::AssetExtras CatalogDb::loadAssetExtras(const QString &sourceId, const QString &assetId,
                                                 bool withAlbums) const {
    QMutexLocker locker(&m_mutex);
    AssetExtras out;
    if (!m_db)
        return out;
    const QByteArray s = sourceId.toUtf8();
    const QByteArray a = assetId.toUtf8();

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db,
                           "SELECT latitude, longitude, edited_checksum FROM assets WHERE source_id = ?1 AND asset_id = ?2 LIMIT 1;",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_text(stmt, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, a.constData(), a.size(), SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        out.found = true;
        if (sqlite3_column_type(stmt, 0) != SQLITE_NULL && sqlite3_column_type(stmt, 1) != SQLITE_NULL) {
            out.latitude = sqlite3_column_double(stmt, 0);
            out.longitude = sqlite3_column_double(stmt, 1);
        }
        out.editedChecksum = columnText(stmt, 2);
    }
    sqlite3_finalize(stmt);
    if (!out.found || !withAlbums)
        return out;

    // idx_album_assets_asset covers (source_id, asset_id).
    if (sqlite3_prepare_v2(m_db,
                           "SELECT al.title FROM album_assets aa "
                           "JOIN albums al ON al.source_id = aa.source_id AND al.album_id = aa.album_id "
                           "WHERE aa.source_id = ?1 AND aa.asset_id = ?2 AND al.is_deleted = 0 "
                           "  AND al.kind != 'folder' AND al.title != '' "
                           "ORDER BY al.title COLLATE NOCASE;",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_text(stmt, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, a.constData(), a.size(), SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.albumTitles.push_back(columnText(stmt, 0));
    sqlite3_finalize(stmt);
    return out;
}

QVector<CatalogDb::Contributor> CatalogDb::loadContributors(const QString &sourceId, const QString &assetId) const {
    QMutexLocker locker(&m_mutex);
    QVector<Contributor> out;
    sqlite3_stmt *stmt = nullptr;
    if (!m_db || sqlite3_prepare_v2(m_db,
                           "SELECT trim(m.given_name || ' ' || m.family_name) AS name, m.is_me FROM assets a "
                           "CROSS JOIN asset_contributors c ON c.asset_row = a.rowid "
                           "CROSS JOIN library_members m ON m.member = c.member "
                           "WHERE a.source_id = ?1 AND a.asset_id = ?2 AND name != '' ORDER BY c.member;",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    const QByteArray s = sourceId.toUtf8();
    const QByteArray a = assetId.toUtf8();
    sqlite3_bind_text(stmt, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, a.constData(), a.size(), SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW)
        out.push_back({columnText(stmt, 0), sqlite3_column_int(stmt, 1) != 0});
    sqlite3_finalize(stmt);
    return out;
}

std::optional<GeoBounds> CatalogDb::geoBounds(Library library) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return std::nullopt;
    const QByteArray sql = (QStringLiteral("SELECT MIN(latitude), MAX(latitude), MIN(longitude), MAX(longitude) FROM assets "
                                           "WHERE is_deleted = 0 AND is_hidden = 0 "
                                           "AND latitude IS NOT NULL AND longitude IS NOT NULL")
                            + excludeNonLibrarySql(QLatin1String("source_id"), hasSharedAlbumsSourceLocked())
                            + librarySql(library, QLatin1String("")) + QLatin1Char(';')).toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sql.constData(), int(sql.size()), &stmt, nullptr)))
        return std::nullopt;
    std::optional<GeoBounds> bounds;
    if (sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_type(stmt, 0) != SQLITE_NULL)
        bounds = GeoBounds{sqlite3_column_double(stmt, 0), sqlite3_column_double(stmt, 1),
                           sqlite3_column_double(stmt, 2), sqlite3_column_double(stmt, 3)};
    readOkLocked(sqlite3_finalize(stmt));
    return bounds;
}

QVector<GeoAsset> CatalogDb::loadGeoAssets(Library library) const {
    QMutexLocker locker(&m_mutex);
    QVector<GeoAsset> out;
    if (!m_db)
        return out;
    const bool hasShared = hasSharedAlbumsSourceLocked();
    QString sql = QStringLiteral(
        "SELECT a.source_id, a.asset_id, COALESCE(m.filename, ''), a.media_kinds, "
        "       a.capture_epoch_ms, a.latitude, a.longitude, "
        "       a.is_favorite, COALESCE(m.item_type, 'image'), a.is_live_photo, a.has_adjustments, "
        "       a.zone_name, a.local_day "
        "FROM assets a "
        "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
        "WHERE a.is_deleted = 0 AND a.is_hidden = 0 "
        "  AND a.latitude IS NOT NULL AND a.longitude IS NOT NULL");
    sql += excludeNonLibrarySql(QLatin1String("a.source_id"), hasShared);
    sql += librarySql(library, QLatin1String("a."));
    sql += QStringLiteral(" ORDER BY a.capture_epoch_ms DESC, a.asset_id DESC;");

    const QByteArray sqlUtf8 = sql.toUtf8();
    sqlite3_stmt *stmt = nullptr;
    if (!readOkLocked(sqlite3_prepare_v2(m_db, sqlUtf8.constData(), int(sqlUtf8.size()), &stmt, nullptr)))
        return out;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        GeoAsset g;
        g.sourceId = columnText(stmt, 0);
        g.assetId = columnText(stmt, 1);
        g.filename = columnText(stmt, 2);
        g.captureEpochMs = sqlite3_column_int64(stmt, 4);
        g.latitude = sqlite3_column_double(stmt, 5);
        g.longitude = sqlite3_column_double(stmt, 6);
        quint8 flags = coverFlags(sqlite3_column_int(stmt, 3));
        if (sqlite3_column_int(stmt, 7) != 0) flags |= FlagFavorite;
        const QString itemType = columnText(stmt, 8);
        if (itemType == QLatin1String("video")) flags |= FlagVideo;
        if (sqlite3_column_int(stmt, 9) != 0) flags |= FlagLivePhoto;
        if (sqlite3_column_int(stmt, 10) != 0) flags |= FlagEdited;
        if (columnText(stmt, 11).startsWith(QLatin1String("SharedSync"))) flags |= FlagShared;
        g.flags = flags;
        g.localDay = sqlite3_column_int(stmt, 12);
        out.push_back(std::move(g));
    }
    readOkLocked(sqlite3_finalize(stmt));
    return out;
}

bool CatalogDb::setAssetLocation(const QString &sourceId, const QString &assetId, double latitude, double longitude) {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;
    const char *sql = "UPDATE assets SET latitude = ?1, longitude = ?2 WHERE source_id = ?3 AND asset_id = ?4;";
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const QByteArray s = sourceId.toUtf8();
    const QByteArray a = assetId.toUtf8();
    sqlite3_bind_double(stmt, 1, latitude);
    sqlite3_bind_double(stmt, 2, longitude);
    sqlite3_bind_text(stmt, 3, s.constData(), s.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, a.constData(), a.size(), SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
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

bool CatalogDb::removeCacheEntry(const QString &cacheKey, CacheTier tier, const QString &expectedRelPath) {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM cache_entries WHERE cache_key=?1 AND tier=?2 AND rel_path=?3;",
                         -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const QByteArray key = cacheKey.toUtf8(), name = cacheTierName(tier).toUtf8(), path = expectedRelPath.toUtf8();
    sqlite3_bind_text(stmt, 1, key.constData(), key.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, name.constData(), name.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, path.constData(), path.size(), SQLITE_TRANSIENT);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(m_db) == 1;
    sqlite3_finalize(stmt);
    return ok;
}

bool CatalogDb::thumbnailInUse(const QString &cacheKey) const {
    QMutexLocker locker(&m_mutex);
    sqlite3_stmt *stmt = nullptr;
    // A photo without a checksum goes by its source and id.
    if (!m_db || sqlite3_prepare_v2(m_db, "SELECT 1 FROM masters WHERE thumb_checksum = ?1 UNION ALL "
                                          "SELECT 1 FROM assets WHERE edited_thumb_checksum = ?1 UNION ALL "
                                          "SELECT 1 FROM assets WHERE source_id = ?2 AND asset_id = ?3 LIMIT 1;",
                                    -1, &stmt, nullptr) != SQLITE_OK)
        return true; // unknown: callers delete what isn't
    const QByteArray key = cacheKey.toUtf8();
    const int bar = key.indexOf('|');
    sqlite3_bind_text(stmt, 1, key.constData(), key.size(), SQLITE_TRANSIENT);
    if (bar >= 0) {
        sqlite3_bind_text(stmt, 2, key.constData(), bar, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, key.constData() + bar + 1, key.size() - bar - 1, SQLITE_TRANSIENT);
    }
    const bool inUse = sqlite3_step(stmt) != SQLITE_DONE;
    sqlite3_finalize(stmt);
    return inUse;
}

QString CatalogDb::lookupCacheRelPath(const QString &cacheKey, CacheTier tier, QString *error) const {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return {};
    const char *sql = "SELECT rel_path FROM cache_entries WHERE cache_key = ?1 AND tier = ?2 LIMIT 1;";
    sqlite3_stmt *stmt = prepareKeptLocked(m_cachePathStmt, sql);
    if (!stmt) {
        if (error)
            *error = QString::fromUtf8(sqlite3_errmsg(m_db));
        return {};
    }
    const StatementUse use(stmt);

    const QByteArray k = cacheKey.toUtf8();
    const QByteArray t = cacheTierName(tier).toUtf8();
    sqlite3_bind_text(stmt, 1, k.constData(), k.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, t.constData(), t.size(), SQLITE_TRANSIENT);

    QString rel;
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW)
        rel = columnText(stmt, 0);
    else if (rc != SQLITE_DONE && error)
        *error = QString::fromUtf8(sqlite3_errmsg(m_db));
    return rel;
}

CatalogDb::ViewerCacheRelPaths CatalogDb::lookupViewerCacheRelPaths(const QString &sourceId,
                                                                    const QString &assetId) const {
    QMutexLocker locker(&m_mutex);
    ViewerCacheRelPaths out;
    if (!m_db)
        return out;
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
    sqlite3_stmt *stmt = prepareKeptLocked(m_viewerPathsStmt, sql);
    if (!stmt)
        return out;
    const StatementUse use(stmt);
    const QByteArray s = sourceId.toUtf8();
    const QByteArray a = assetId.toUtf8();
    sqlite3_bind_text(stmt, 1, s.constData(), s.size(), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, a.constData(), a.size(), SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        out.displayChecksumKey = columnText(stmt, 0);
        out.displayChecksumRelPath = columnText(stmt, 1);
        out.displayCompositeRelPath = columnText(stmt, 2);
        out.originalChecksumKey = columnText(stmt, 3);
        out.originalChecksumRelPath = columnText(stmt, 4);
        out.originalCompositeRelPath = columnText(stmt, 5);
    }
    return out;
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

bool CatalogDb::touchCacheEntry(const QString &cacheKey, CacheTier tier, qint64 nowEpochMs, int waitMs) {
    QMutexLocker locker(&m_mutex);
    if (!m_db)
        return false;
    const BusyTimeoutScope wait(m_db, waitMs);
    const char *sql = "UPDATE cache_entries SET last_access_epoch_ms = MAX(last_access_epoch_ms, ?1) WHERE cache_key = ?2 AND tier = ?3;";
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
                                            std::optional<CacheTier> excludeTier, const QSet<QString> &keep) {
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

    {
        // Eviction runs again after the next download; don't hold the connection (and
        // every lookup queued on it) for seconds while chitra-sync writes.
        const BusyTimeoutScope shortWait(m_db, kEvictLockWaitMs);
        if (!execSql("BEGIN IMMEDIATE;"))
            return evicted;
    }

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
                if (keep.contains(v.relPath))
                    continue;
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
