// Versioned schema migrations for catalog.db, shared with chitra-sync.
//
// The SQL lives once, in share/migrations/NNN_name.sql; CMake embeds those files
// as :/migrations/*, and chitra-sync ships the same files as package data
// (sync/src/chitra_sync/schema.py follows the same rules). PRAGMA user_version
// records the last step applied. Pending steps run in one BEGIN IMMEDIATE
// transaction after a WAL-consistent backup, and the version is read again once
// the lock is held, so whichever process loses the race waits and then skips.

#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

struct sqlite3;

namespace chitra {

struct MigrationStep {
    int version = 0;
    QString fileName; // "007_baseline.sql"
    QByteArray sql;
};

struct MigrationOutcome {
    // Busy: not tried, as something else uses the library (CatalogDb::upgradeAndOpenReadOnly, or open() under
    // another Chitra window).
    enum class Status { UpToDate, Migrated, TooNew, Failed, Busy };
    Status status = Status::Failed;
    int fromVersion = 0;
    int toVersion = 0;
    QVector<int> applied;
    QString backupPath; // Copy taken before changing anything; kept on failure.
    QString error;      // English detail (SQLite message) when status is Failed.
};

class SchemaMigrations {
public:
    static constexpr int kMaxBackups = 3;
    // How long open() waits for another process that is migrating the same file.
    static constexpr int kLockTimeoutMs = 60000;

    static QString defaultDirectory() { return QStringLiteral(":/migrations"); }

    // Reads NNN_name.sql files ordered by version. The first is the baseline a new database
    // starts from; the rest must follow it without gaps.
    static QVector<MigrationStep> load(const QString &directory, QString *errorOut = nullptr);

    // Brings db (opened on dbPath) up to steps.last().version. Never writes to a
    // database whose user_version is newer than that, or older than the baseline. Restores busyTimeoutMs before returning.
    // beforeUpgrade runs before an existing database is changed; what it returns, unless empty, is
    // the error that stops the migration.
    static MigrationOutcome migrate(sqlite3 *db, const QString &dbPath, const QVector<MigrationStep> &steps,
                                    int maxBackups = kMaxBackups, int busyTimeoutMs = 5000,
                                    const std::function<QString()> &beforeUpgrade = {});

    static QString backupDirectory(const QString &dbPath);
    static QStringList listBackups(const QString &dbPath); // Absolute paths, oldest first.
    static int userVersion(sqlite3 *db, bool *ok = nullptr);
};

} // namespace chitra
