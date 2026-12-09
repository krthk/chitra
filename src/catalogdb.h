// SQLite WAL catalog shared between the Qt UI (reader + local writer) and chitra-sync (iCloud writer).

#pragma once

#include <QCoreApplication>
#include <QMutex>
#include <QString>
#include <QStringList>
#include <QVector>

#include <optional>

#include "schemamigrations.h"
#include "types.h"

struct sqlite3;

namespace chitra {

class CatalogDb {
    Q_DECLARE_TR_FUNCTIONS(CatalogDb)

public:
    // migrationsDir defaults to the SQL embedded from share/migrations (tests pass their own).
    explicit CatalogDb(const QString &dbPath, const QString &migrationsDir = QString());
    ~CatalogDb();

    CatalogDb(const CatalogDb &) = delete;
    CatalogDb &operator=(const CatalogDb &) = delete;

    bool open(QString *errorOut = nullptr);
    void close();
    bool isOpen() const { return m_db != nullptr; }
    QString dbPath() const { return m_dbPath; }
    // What the last open() found and did to the schema (see SchemaMigrations).
    const MigrationOutcome &migrationOutcome() const { return m_migration; }

    // Source registry
    bool upsertSource(const SourceInfo &source);
    bool removeSource(const QString &sourceId);
    bool markSourceOpened(const QString &sourceId, qint64 epochMs);
    QVector<SourceInfo> listSources() const;

    // Asset queries (indexed, ordered capture_epoch_ms DESC). With includeLocal false, assets of
    // kind='local' sources are left out (read-only filter; rows stay in the catalog).
    QVector<LightAsset> loadLightAssets(const QString &sourceFilter = QString(),
                                        bool favoritesOnly = false, bool includeLocal = true) const;
    std::optional<LightAsset> getAsset(const QString &sourceId, const QString &assetId) const;
    int countAssets(const QString &sourceFilter = QString(), bool favoritesOnly = false,
                    bool includeLocal = true) const;
    int countNewSince(const QString &sourceFilter, qint64 sinceEpochMs, bool includeLocal = true) const;

    // Local source batch sync (replaces assets for sourceId atomically)
    bool syncLocalAssets(const QString &sourceId, const QVector<LightAsset> &assets);

    // Two-tier cache bookkeeping
    bool recordCacheEntry(const QString &cacheKey, CacheTier tier,
                          const QString &relPath, qint64 sizeBytes, qint64 nowEpochMs);
    QString lookupCacheRelPath(const QString &cacheKey, CacheTier tier) const;
    bool hasCacheEntry(const QString &cacheKey, CacheTier tier) const;
    bool touchCacheEntry(const QString &cacheKey, CacheTier tier, qint64 nowEpochMs);
    qint64 tierTotalBytes(CacheTier tier) const;
    qint64 tierTotalBytes(const QVector<CacheTier> &tiers) const;
    // Removes oldest cache_entries across tiers until total <= budgetBytes; returns evicted rel_paths.
    QStringList evictTiersOverBudget(const QVector<CacheTier> &tiers, qint64 budgetBytes,
                                     const QString &excludeKey = QString(),
                                     std::optional<CacheTier> excludeTier = std::nullopt);
    // Deletes all cache_entries for the given tiers in one transaction and returns their rel_paths.
    QStringList clearTiers(const QVector<CacheTier> &tiers);

private:
    bool execSql(const char *sql, QString *errorOut = nullptr);

    QString m_dbPath;
    QString m_migrationsDir;
    MigrationOutcome m_migration;
    sqlite3 *m_db = nullptr;
    mutable QMutex m_mutex;
};

} // namespace chitra
