// SQLite WAL catalog shared between the Qt UI (reader + local writer) and chitra-sync (iCloud writer).

#pragma once

#include <QCoreApplication>
#include <QHash>
#include <QMutex>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>
#include <tuple>

#include <functional>
#include <optional>

#include "catalogsnapshot.h"
#include "schemamigrations.h"
#include "types.h"

struct sqlite3;
struct sqlite3_stmt;

namespace chitra {

// " AND ..." terms that hold asset rows to one library, or to a view's own conditions
// (Favorites, media types, Recently Added, Edited, held deletions). prefix is the assets
// table alias ("a." or empty).
QString librarySql(Library library, QLatin1String prefix);
QString viewFilterSql(const CatalogFilter &filter, QLatin1String prefix);

// What else uses the library in dataDir, which a command must not upgrade under (#704): a Chitra window
// (of this login's data directory, SingleInstance; without a session bus one can't be ruled out), chitra-sync's
// server, also one being started, or getting search ready: after the window closed, or a build's worker. With the catalog older than this build, each is from before the
// update. One line in English to refuse with; empty when nothing does. Stops nothing.
QString whatElseUsesTheLibrary(const QString &dataDir);

class CatalogDb {
    Q_DECLARE_TR_FUNCTIONS(CatalogDb)

public:
    // migrationsDir defaults to the SQL embedded from share/migrations (tests pass their own).
    explicit CatalogDb(const QString &dbPath, const QString &migrationsDir = QString());
    ~CatalogDb();

    CatalogDb(const CatalogDb &) = delete;
    CatalogDb &operator=(const CatalogDb &) = delete;

    // Applies pending migrations first. Refuses to while another Chitra window has the library open
    // (one from before an update, on another session bus): then migrationOutcome() is Busy (#729).
    bool open(QString *errorOut = nullptr);
    // For the app's own extra writers after startup: never creates, migrates or stops
    // chitra-sync, and refuses a catalog whose schema isn't exactly this build's (#735).
    bool openExisting(QString *errorOut = nullptr);
    // For the app's own extra readers: never creates, migrates or writes the catalog, and
    // refuses one whose schema isn't exactly this build's. Errors are in English.
    bool openReadOnly(QString *errorOut = nullptr);
    // For the commands and MCP only (#704): openReadOnly(), but a catalog older than this build is
    // first upgraded with open()'s migration (backup, migration lock), unless atWork() names something
    // else that uses the library. Then nothing is changed or stopped: migrationOutcome() is Busy and
    // the error is what atWork() said. A newer catalog is refused unchanged. One that failed to upgrade is not
    // tried again in this process: the same error instead.
    bool upgradeAndOpenReadOnly(QString *errorOut, const std::function<QString()> &atWork);
    // The connection, for queries that live outside this class (catalogquery.cpp).
    sqlite3 *handle() const { return m_db; }
    void close();
    bool isOpen() const { return m_db != nullptr; }
    QString dbPath() const { return m_dbPath; }
    // What the last open() or upgradeAndOpenReadOnly() found and did to the schema (see SchemaMigrations).
    const MigrationOutcome &migrationOutcome() const { return m_migration; }

    // Source registry
    bool upsertSource(const SourceInfo &source);
    // Photos added to iCloud after this are marked new. Stored as sources.last_opened_epoch_ms.
    bool setNewPhotosCutoff(const QString &sourceId, qint64 epochMs);
    // withCounts=false leaves itemCount at 0 and skips counting every photo per source.
    QVector<SourceInfo> listSources(bool withCounts = true) const;

    // Asset queries (indexed, ordered capture_epoch_ms DESC).
    QVector<LightAsset> loadLightAssets(const QString &sourceFilter = QString(), bool favoritesOnly = false) const;
    std::optional<LightAsset> getAsset(const QString &sourceId, const QString &assetId) const;
    // Whether another program may have this photo (`chitra show`, `export` and `propose`): not one that is
    // unknown, hidden, deleted, or whose deletion iCloud reported and sync hasn't applied yet.
    bool mayLeaveApp(const QString &sourceId, const QString &assetId) const;
    // Why each photo can't go into a user album ("" for one that can), in English, with its
    // filename; in the order asked. For AlbumProposal.
    struct AlbumCandidate {
        QString assetId;
        QString filename;
        QString problem;
    };
    QVector<AlbumCandidate> albumCandidates(const QStringList &assetIds) const;
    // Which of these posts of a Shared Album the user may take out of it, in the order given (album_assets.can_remove).
    QStringList removablePosts(const QString &albumId, const QStringList &assetIds) const;
    // The file an upload placeholder (source 'upload', asset id 'u<upload_id>') stands for;
    // empty once the upload has landed or was discarded.
    QString uploadPath(const QString &placeholderId) const;
    // Every row of the upload queue: (upload_id, path, state, error_code).
    QVector<std::tuple<qint64, QString, QString, QString>> pendingUploads() const;
    int countAssets(const QString &sourceFilter = QString(), bool favoritesOnly = false) const;
    // Whether the catalog holds any visible iCloud Shared Library photo (one index probe).
    bool hasSharedLibrary() const;
    // The library to read for the user's choice: both, unless there is a Shared Library.
    Library effectiveLibrary(Library chosen) const {
        return chosen != Library::Both && hasSharedLibrary() ? chosen : Library::Both;
    }
    // Library-wide count of each MediaKind bit, in bit order (kMediaKindCount entries).
    QVector<int> countMediaKinds(Library library = Library::Both) const;
    int countAssetsForFilter(const CatalogFilter &filter) const;
    // The burst stacks (#29): the top photo's compositeKey -> how many photos its stack has, which are itself and the
    // frames folded under it. A frame picked or favorited has a tile of its own and isn't in it.
    QHash<QString, int> loadBurstCounts() const;
    // The photos of the stack with this top photo, oldest first. Empty for any other photo.
    QVector<LightAsset> loadBurstFrames(const QString &sourceId, const QString &assetId) const;
    // Of these photos, those not deleted or hidden since, as they are now.
    QVector<LightAsset> stillThere(const QVector<LightAsset> &photos) const;
    // Recently Deleted: compositeKey -> expunge_epoch_ms, for the rows that have one.
    QHash<QString, qint64> loadDeletedExpiry() const;
    // newestAddedMs: the latest added time among the counted photos, 0 when there are none.
    int countNewSince(const QString &sourceFilter, qint64 sinceEpochMs, qint64 *newestAddedMs = nullptr,
                      Library library = Library::Both) const;

    // Albums & Shared Albums (F2.1 / F4.7)
    // Counts and activity cover the library's photos only; Shared Albums always count all theirs.
    // On a database error the list is empty or cut short, and *error (if given) says why.
    QVector<AlbumInfo> listAlbums(const QString &sourceFilter = QString(), Library library = Library::Both,
                                  QString *error = nullptr) const;
    bool upsertAlbum(const AlbumInfo &album);
    bool replaceAlbumAssets(const QString &sourceId, const QString &albumId, const QStringList &assetIds);

    // Geospatial index (Map view)
    int countGeoAssets(Library library = Library::Both) const;
    QVector<GeoAsset> loadGeoAssets(Library library = Library::Both) const;
    // The box around all of loadGeoAssets(), much sooner than those are read. Empty when there are none.
    std::optional<GeoBounds> geoBounds(Library library = Library::Both) const;
    bool setAssetLocation(const QString &sourceId, const QString &assetId, double latitude, double longitude);

    // Who added a Shared Library photo (#43), nearly always one: those whose name iCloud gave. Read on demand.
    struct Contributor {
        QString name; // plain text from iCloud
        bool isMe = false;
    };
    QVector<Contributor> loadContributors(const QString &sourceId, const QString &assetId) const;

    // Grid index reads (F0.8), run by CatalogLoader on its own connection. beginRead/endRead
    // wrap several reads in one WAL snapshot so the day skeleton, counts and rows agree.
    bool beginRead();
    void endRead();
    // Whether any of the reads since beginRead() failed. Each of them just returns what it got, so what
    // they gave is worth showing, but not worth keeping for as long as revision() stands still.
    bool readFailed() const;
    // (local_day, photos) for the filter in grid order, from the covering day index.
    QVector<QPair<int, int>> loadDayCounts(const CatalogFilter &filter) const;
    // Highest assets.rowid; rows inserted later get a larger one.
    qint64 maxAssetRowid() const;
    // Moves with every write to what the grid, the counts, the album list and the map read, and with
    // every removed preview, by any process (migration 026). 0: could not be read. Call it inside the
    // read it is for, or before it: a write in between is then read again, not missed.
    qint64 revision() const;
    // Streams the filter's photos in grid order. afterRowid >= 0 limits it to rows inserted
    // after that rowid (a rowid range scan). The sink returns false to stop early.
    bool streamGridAssets(const CatalogFilter &filter, qint64 afterRowid,
                          const std::function<bool(const GridAssetRow &)> &sink) const;

    // Everyone with a name, by name, merges followed. Runs on every catalog update.
    // `merged`, if given, gets whom each of those merged into another is part of.
    QVector<NamedPerson> loadNamedPeople(QHash<QString, QString> *merged = nullptr) const;
    // Whom iCloud Photos merged this person into, itself for nobody. `targets`: merge_target by person.
    static QString mergedInto(const QHash<QString, QString> &targets, const QString &id);

    // Two-tier cache bookkeeping
    bool recordCacheEntry(const QString &cacheKey, CacheTier tier,
                          const QString &relPath, qint64 sizeBytes, qint64 nowEpochMs);
    // Empty when there is no entry, and on a database error, which sets *error (if given).
    QString lookupCacheRelPath(const QString &cacheKey, CacheTier tier, QString *error = nullptr) const;
    // Resolves the viewer's cached display and (for unedited photos) original relative paths
    // (both checksum-keyed primary and composite-key fallback) in one indexed SQL statement (#537).
    struct ViewerCacheRelPaths {
        QString displayChecksumKey;
        QString displayChecksumRelPath;
        QString displayCompositeRelPath;
        QString originalChecksumKey;
        QString originalChecksumRelPath;
        QString originalCompositeRelPath;
    };
    ViewerCacheRelPaths lookupViewerCacheRelPaths(const QString &sourceId, const QString &assetId) const;
    bool hasCacheEntry(const QString &cacheKey, CacheTier tier) const;
    bool removeCacheEntry(const QString &cacheKey, CacheTier tier, const QString &expectedRelPath);
    // Whether any photo still has this thumbnail. Reads the whole table: for rare checks only.
    bool thumbnailInUse(const QString &cacheKey) const;
    // An older use never replaces a newer one: two threads may be writing noted uses.
    // waitMs: how long to wait for chitra-sync's write lock.
    bool touchCacheEntry(const QString &cacheKey, CacheTier tier, qint64 nowEpochMs, int waitMs);
    qint64 tierTotalBytes(CacheTier tier) const;
    qint64 tierTotalBytes(const QVector<CacheTier> &tiers) const;
    // Longest wait for the write lock before an eviction pass gives up (it is retried).
    static constexpr int kEvictLockWaitMs = 100;
    // Removes oldest cache_entries across tiers until total <= budgetBytes; returns evicted rel_paths.
    // Never one whose rel_path is in `keep`.
    QStringList evictTiersOverBudget(const QVector<CacheTier> &tiers, qint64 budgetBytes,
                                     const QString &excludeKey = QString(),
                                     std::optional<CacheTier> excludeTier = std::nullopt,
                                     const QSet<QString> &keep = {});
    // Deletes all cache_entries for the given tiers in one transaction and returns their rel_paths.
    QStringList clearTiers(const QVector<CacheTier> &tiers);

private:
    // What to tell the user of a migration that was refused or failed; empty for one that wasn't.
    static QString upgradeError(const MigrationOutcome &outcome);
    // atWork: null never upgrades.
    bool openForReading(QString *errorOut, const std::function<QString()> *atWork);
    // Brings m_db up to the schema of steps (none: loading them failed with loadErr); what to
    // tell the user when it can't, or empty. Holds m_mutex.
    QString migrateLocked(const QVector<MigrationStep> &steps, const QString &loadErr,
                          const std::function<QString()> &beforeUpgrade);
    // Closes what open left; false.
    bool closeFailedLocked(const QString &message, QString *errorOut);
    // Opens the file and reads the versions of this build's schema and its own; what went wrong, or empty.
    QString openAtLocked(int flags, QVector<MigrationStep> *steps, int *version);
    bool execSql(const char *sql, QString *errorOut = nullptr);
    bool hasSharedAlbumsSourceLocked() const;
    int countAlbumAssets(const CatalogFilter &filter) const;

    QString m_dbPath;
    QString m_migrationsDir;
    MigrationOutcome m_migration;
    sqlite3 *m_db = nullptr;
    // Every image request runs these two: prepared once, used and reset under m_mutex, and
    // finalized by close().
    mutable sqlite3_stmt *m_assetStmt = nullptr;
    mutable sqlite3_stmt *m_cachePathStmt = nullptr;
    mutable sqlite3_stmt *m_viewerPathsStmt = nullptr;
    mutable bool m_readFailed = false;
    mutable QMutex m_mutex;
};

} // namespace chitra
