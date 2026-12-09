// Versioned schema migrations for catalog.db, shared with chitra-sync.
//
// The SQL lives once, in share/migrations/NNN_name.sql; CMake embeds those files
// as :/migrations/*, and chitra-sync ships the same files as package data
// (sync/src/chitra_sync/schema.py follows the same rules). PRAGMA user_version
// records the last step applied. Pending steps run in one BEGIN IMMEDIATE
// transaction after a WAL-consistent backup, and the version is read again once
// the lock is held, so whichever process loses the race waits and then skips.
// A "-- skip-if: <query>" line skips a step's body when the query returns a row
// (for steps that must also apply to pre-versioning v0.1 databases).

#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>

struct sqlite3;

namespace chitra {

struct MigrationStep {
    int version = 0;
    QString fileName; // "001_initial_schema.sql"
    QByteArray sql;
    QStringList skipIf;
};

struct MigrationOutcome {
    enum class Status { UpToDate, Migrated, TooNew, Failed };
    Status status = Status::Failed;
    int fromVersion = 0;
    int toVersion = 0;
    QVector<int> applied;
    QVector<int> skipped;
    QString backupPath; // Copy taken before changing anything; kept on failure.
    QString error;      // English detail (SQLite message) when status is Failed.
};

class SchemaMigrations {
public:
    static constexpr int kMaxBackups = 3;
    // How long open() waits for another process that is migrating the same file.
    static constexpr int kLockTimeoutMs = 60000;

    static QString defaultDirectory() { return QStringLiteral(":/migrations"); }

    // Reads NNN_name.sql files ordered by version; they must be numbered 1..N without gaps.
    static QVector<MigrationStep> load(const QString &directory, QString *errorOut = nullptr);
    static QStringList parseSkipIf(const QByteArray &sql);

    // Brings db (opened on dbPath) up to steps.last().version. Never writes to a
    // database whose user_version is newer than that. Restores busyTimeoutMs before returning.
    static MigrationOutcome migrate(sqlite3 *db, const QString &dbPath, const QVector<MigrationStep> &steps,
                                    int maxBackups = kMaxBackups, int busyTimeoutMs = 5000);

    static QString backupDirectory(const QString &dbPath);
    static QStringList listBackups(const QString &dbPath); // Absolute paths, oldest first.
    static int userVersion(sqlite3 *db, bool *ok = nullptr);
};

} // namespace chitra
