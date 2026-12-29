// Schema migration tests (F0.3): runner behaviour, and agreement with chitra-sync.

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QtConcurrent>
#include <QtTest>

#include <sqlite3.h>

#include "catalogdb.h"
#include "schemamigrations.h"

using chitra::CatalogDb;
using chitra::MigrationOutcome;
using chitra::SchemaMigrations;

namespace {

// A row in each table dataDump() reads.
const char *kSampleRows = R"SQL(
    INSERT INTO masters (source_id, master_id, filename, item_type, thumb_checksum, medium_checksum)
        VALUES ('icloud', 'M_img', 'IMG_1.HEIC', 'image', 't1', 'm1');
    INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, edited_checksum)
        VALUES ('icloud', 'A_img', 'PrimarySync', 'M_img', 1700000000000, 'e1');
    INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, initial_crawl_done)
        VALUES ('icloud', 'PrimarySync', 'tok', 1, 1);
)SQL";

// The version every v0.1 release shipped: 007_baseline.sql.
constexpr int kV01 = 7;

// A further step, as the next schema change would add one.
const QByteArray kNextStep = "ALTER TABLE assets ADD COLUMN next_step INTEGER NOT NULL DEFAULT 7;\n";

bool execRaw(const QString &path, const QByteArray &sql) {
    sqlite3 *db = nullptr;
    if (sqlite3_open(path.toUtf8().constData(), &db) != SQLITE_OK)
        return false;
    const bool ok = sqlite3_exec(db, sql.constData(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    return ok;
}

// Rows of a query, each row's columns joined by '|'.
QStringList query(const QString &path, const char *sql) {
    QStringList rows;
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(path.toUtf8().constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return {QStringLiteral("<cannot open>")};
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            QStringList cols;
            for (int i = 0; i < sqlite3_column_count(stmt); ++i) {
                const unsigned char *text = sqlite3_column_text(stmt, i);
                cols << (text ? QString::fromUtf8(reinterpret_cast<const char *>(text)) : QStringLiteral("NULL"));
            }
            rows << cols.join(QLatin1Char('|'));
        }
    } else {
        rows << QStringLiteral("<error: %1>").arg(QString::fromUtf8(sqlite3_errmsg(db)));
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return rows;
}

int userVersion(const QString &path) {
    const QStringList rows = query(path, "PRAGMA user_version;");
    return rows.isEmpty() ? -1 : rows.first().toInt();
}

QStringList schemaDump(const QString &path) {
    return query(path, "SELECT type, name, tbl_name, sql FROM sqlite_master ORDER BY type, name;");
}

QStringList dataDump(const QString &path) {
    return query(path, "SELECT 'm', master_id, item_type, thumb_checksum, medium_checksum, resources_json FROM masters "
                       "UNION ALL SELECT 'a', asset_id, master_id, edited_checksum, capture_epoch_ms, '' FROM assets "
                       "UNION ALL SELECT 'z', zone_name, sync_token, crawl_offset, initial_crawl_done, '' FROM sync_zones "
                       "ORDER BY 1, 2;");
}

int latestVersion() {
    return SchemaMigrations::load(SchemaMigrations::defaultDirectory()).last().version;
}

QString shareMigrations() {
    return QStringLiteral(CHITRA_SOURCE_DIR "/share/migrations");
}

// Copies the shipped migrations up to version `upTo` (all when -1) into dir, plus any extra files.
bool writeMigrationSet(const QString &dir, int upTo, const QMap<QString, QByteArray> &extra = {}) {
    QDir().mkpath(dir);
    const QStringList names = QDir(shareMigrations()).entryList({"*.sql"}, QDir::Files, QDir::Name);
    for (const QString &name : names)
        if ((upTo < 0 || name.left(3).toInt() <= upTo) && !QFile::copy(shareMigrations() + "/" + name, dir + "/" + name))
            return false;
    for (auto it = extra.begin(); it != extra.end(); ++it) {
        QFile f(dir + "/" + it.key());
        if (!f.open(QIODevice::WriteOnly) || f.write(it.value()) != it.value().size())
            return false;
    }
    return true;
}

QString nextStepName() {
    return QStringLiteral("%1_next.sql").arg(latestVersion() + 1, 3, 10, QLatin1Char('0'));
}

// A catalog at the shipped schema with sample rows.
bool makePopulatedDatabase(const QString &path) {
    {
        CatalogDb db(path);
        if (!db.open())
            return false;
    }
    return execRaw(path, kSampleRows);
}

// Runs chitra-sync's migration runner on dbPath; returns its exit code (-2 if Python can't start).
int runPythonMigrate(const QString &dbPath, QString *output = nullptr) {
    QProcess proc;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("PYTHONPATH", QStringLiteral(CHITRA_SOURCE_DIR "/sync/src"));
    proc.setProcessEnvironment(env);
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start(QStringLiteral(CHITRA_SYNC_PYTHON),
               {"-c", "import sys; from chitra_sync.schema import migrate; print(migrate(sys.argv[1]))", dbPath});
    if (!proc.waitForStarted(10000))
        return -2;
    proc.waitForFinished(120000);
    if (output)
        *output = QString::fromUtf8(proc.readAll());
    return proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : -1;
}

} // namespace

// A v0.1 release catalog (schema kV01) holding kSampleRows, built in path's directory.
bool makeV01Catalog(const QString &path) {
    const QString v01Dir = QFileInfo(path).absolutePath() + QStringLiteral("/v01");
    if (!writeMigrationSet(v01Dir, kV01))
        return false;
    {
        CatalogDb db(path, v01Dir);
        if (!db.open())
            return false;
    }
    return userVersion(path) == kV01 && execRaw(path, kSampleRows);
}

class MigrationTests : public QObject {
    Q_OBJECT

private slots:
    void embeddedMigrationsMatchShareDirectory() {
        // :/migrations is generated from share/migrations at build time; a stale
        // build or a missing CMake glob would make the UI run different SQL.
        const QDir embedded(SchemaMigrations::defaultDirectory());
        const QDir source(shareMigrations());
        const QStringList names = source.entryList({"*.sql"}, QDir::Files, QDir::Name);
        QVERIFY(!names.isEmpty());
        QCOMPARE(embedded.entryList({"*"}, QDir::Files, QDir::Name), names);
        for (const QString &name : names) {
            QFile a(embedded.filePath(name)), b(source.filePath(name));
            QVERIFY(a.open(QIODevice::ReadOnly) && b.open(QIODevice::ReadOnly));
            QVERIFY2(a.readAll() == b.readAll(), qPrintable(name + " differs from the embedded copy"));
        }
        QString err;
        QCOMPARE(SchemaMigrations::load(embedded.path(), &err).size(), names.size());
        QVERIFY2(err.isEmpty(), qPrintable(err));
        QFile latestFile(source.filePath(QStringLiteral("LATEST")));
        QVERIFY2(latestFile.open(QIODevice::ReadOnly), "share/migrations/LATEST is missing");
        QCOMPARE(QString::fromUtf8(latestFile.readAll()).trimmed(), names.last());
    }

    void loaderRejectsGapsAndBadNames() {
        QTemporaryDir dir;
        QVERIFY(writeMigrationSet(dir.path(), kV01, {{"009_gap.sql", "SELECT 1;"}}));
        QString err;
        QVERIFY(SchemaMigrations::load(dir.path(), &err).isEmpty());
        QVERIFY(err.contains("without gaps"));

        QTemporaryDir bad;
        QVERIFY(writeMigrationSet(bad.path(), kV01, {{"2_Bad.sql", "SELECT 1;"}}));
        QVERIFY(SchemaMigrations::load(bad.path(), &err).isEmpty());
        QVERIFY(err.contains("NNN_name.sql"));
    }

    void freshDatabaseGetsEveryStepWithoutBackup() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        CatalogDb db(path);
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));
        QCOMPARE(db.migrationOutcome().status, MigrationOutcome::Status::Migrated);
        QCOMPARE(db.migrationOutcome().fromVersion, 0);
        QCOMPARE(db.migrationOutcome().toVersion, latestVersion());
        QCOMPARE(db.migrationOutcome().applied.first(), kV01); // the baseline, then every later step
        QVERIFY(db.migrationOutcome().backupPath.isEmpty());
        db.close();

        QCOMPARE(userVersion(path), latestVersion());
        QCOMPARE(query(path, "SELECT name FROM pragma_table_info('sync_zones') WHERE name = 'crawl_offset';"),
                 QStringList{"crawl_offset"});
        QCOMPARE(query(path, "PRAGMA journal_mode;"), QStringList{"wal"});
        QVERIFY(!QDir(SchemaMigrations::backupDirectory(path)).exists());

        // Opening again is the fast path: nothing to do.
        CatalogDb again(path);
        QVERIFY(again.open());
        QCOMPARE(again.migrationOutcome().status, MigrationOutcome::Status::UpToDate);
    }

    void v01CatalogUpgradesToTheSchemaANewCatalogGets() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makeV01Catalog(path));
        const QStringList dataBefore = dataDump(path);

        CatalogDb db(path);
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));
        QCOMPARE(db.migrationOutcome().fromVersion, kV01);
        QCOMPARE(db.migrationOutcome().applied.first(), kV01 + 1);
        QVERIFY(!db.migrationOutcome().backupPath.isEmpty());
        db.close();
        QCOMPARE(dataDump(path), dataBefore);

        const QString fresh = dir.filePath("fresh.db");
        {
            CatalogDb f(fresh);
            QVERIFY(f.open());
        }
        for (const QString &table : query(fresh, "SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name;")) {
            const QByteArray info = "PRAGMA table_xinfo(" + table.toUtf8() + ");";
            QCOMPARE(query(path, info.constData()), query(fresh, info.constData()));
        }
        const char *names = "SELECT type, name, tbl_name FROM sqlite_master ORDER BY type, name;";
        QCOMPARE(query(path, names), query(fresh, names));
    }

    void preReleaseCatalogIsRefusedUntouched() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(execRaw(path, "CREATE TABLE assets (asset_id TEXT); PRAGMA user_version = 6;"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray before = file.readAll();
        file.close();

        CatalogDb db(path);
        QString err;
        QVERIFY(!db.open(&err));
        QCOMPARE(db.migrationOutcome().status, MigrationOutcome::Status::Failed);
        QVERIFY2(err.contains("pre-release build") && err.contains("Chitra 0.1.1"), qPrintable(err));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), before);
        QVERIFY(!QDir(SchemaMigrations::backupDirectory(path)).exists());
    }

    void nextStepRunsOnlyTheNewStepAfterABackup() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makePopulatedDatabase(path));
        const QStringList dataBefore = dataDump(path);
        const QString next = dir.filePath("next");
        QVERIFY(writeMigrationSet(next, -1, {{nextStepName(), kNextStep}}));

        CatalogDb db(path, next);
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));
        const MigrationOutcome &outcome = db.migrationOutcome();
        QCOMPARE(outcome.fromVersion, latestVersion());
        QCOMPARE(outcome.applied, QVector<int>{latestVersion() + 1});
        db.close();
        QCOMPARE(query(path, "SELECT next_step FROM assets;"), QStringList{"7"});
        QCOMPARE(dataDump(path), dataBefore);
        // The backup is the catalog as it was before the step.
        QVERIFY(QFileInfo::exists(outcome.backupPath));
        QCOMPARE(userVersion(outcome.backupPath), latestVersion());
        QCOMPARE(dataDump(outcome.backupPath), dataBefore);
        QCOMPARE(QFile::permissions(outcome.backupPath) & (QFile::ReadGroup | QFile::ReadOther), QFile::Permissions());
    }

    void failingMigrationRollsBackAndKeepsBackup() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makePopulatedDatabase(path));
        const QStringList schemaBefore = schemaDump(path);
        const QStringList dataBefore = dataDump(path);

        // Next step changes data and adds a table before it fails; none of it may stick.
        const QString brokenName = QStringLiteral("%1_broken.sql").arg(latestVersion() + 1, 3, 10, QLatin1Char('0'));
        const QString broken = dir.filePath("broken");
        QVERIFY(writeMigrationSet(broken, -1, {{brokenName,
                                               "CREATE TABLE half_done (x);\n"
                                               "UPDATE assets SET edited_checksum = 'clobbered';\n"
                                               "INSERT INTO no_such_table VALUES (1);\n"}}));
        QStringList backups;
        for (int attempt = 0; attempt < 5; ++attempt) {
            CatalogDb db(path, broken);
            QString err;
            QVERIFY(!db.open(&err));
            QVERIFY(!db.isOpen());
            QCOMPARE(db.migrationOutcome().status, MigrationOutcome::Status::Failed);
            QVERIFY2(err.contains(brokenName) && err.contains("no_such_table"), qPrintable(err));
            QVERIFY2(err.contains("Nothing was changed") && err.contains(db.migrationOutcome().backupPath),
                     qPrintable(err));
            QVERIFY(QFileInfo::exists(db.migrationOutcome().backupPath));
            backups << db.migrationOutcome().backupPath;
        }
        QCOMPARE(userVersion(path), latestVersion());
        QCOMPARE(schemaDump(path), schemaBefore);
        QCOMPARE(dataDump(path), dataBefore);
        // Retention: only the newest three copies are kept, including the latest one.
        const QStringList kept = SchemaMigrations::listBackups(path);
        QCOMPARE(kept.size(), SchemaMigrations::kMaxBackups);
        QCOMPARE(kept.last(), backups.last());
        QCOMPARE(dataDump(kept.last()), dataBefore);
    }

    // A command (#704) upgrades as the window does, then reads on a connection that can't write.
    void commandOpenUpgradesAndReads() {
        const auto alone = [] { return QString(); };
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makePopulatedDatabase(path));
        const QStringList schemaBefore = schemaDump(path);
        const QStringList dataBefore = dataDump(path);
        const QString brokenName = QStringLiteral("%1_broken.sql").arg(latestVersion() + 1, 3, 10, QLatin1Char('0'));
        const QString broken = dir.filePath("broken"), next = dir.filePath("next");
        QVERIFY(writeMigrationSet(broken, -1, {{brokenName, "CREATE TABLE half_done (x);\n"
                                                            "INSERT INTO no_such_table VALUES (1);\n"}}));
        QVERIFY(writeMigrationSet(next, -1, {{nextStepName(), kNextStep}}));

        { // The app's own readers and secondary writers never migrate or create a missing DB (#735).
            CatalogDb db(path, next);
            QString err;
            QVERIFY(!db.openReadOnly(&err));
            QVERIFY2(err.contains("Open the Chitra window"), qPrintable(err));
            QVERIFY(!db.openExisting(&err));
            QVERIFY2(err.contains("does not match"), qPrintable(err));
        }
        {
            const QString missing = dir.filePath("missing.db");
            CatalogDb db(missing);
            QString err;
            QVERIFY(!db.openExisting(&err));
            QVERIFY(!QFile::exists(missing));
            CatalogDb current(path);
            QVERIFY2(current.openExisting(&err), qPrintable(err));
            chitra::SourceInfo src;
            src.sourceId = QStringLiteral("icloud");
            src.kind = QStringLiteral("icloud");
            src.label = QStringLiteral("iCloud Photos");
            QVERIFY(current.upsertSource(src));
            QVERIFY(current.setNewPhotosCutoff(QStringLiteral("icloud"), 42));
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open_v2(path.toUtf8().constData(), &raw, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            QCOMPARE(sqlite3_prepare_v2(raw, "SELECT last_opened_epoch_ms FROM sources WHERE source_id = 'icloud';", -1, &stmt, nullptr), SQLITE_OK);
            QCOMPARE(sqlite3_step(stmt), SQLITE_ROW);
            QCOMPARE(sqlite3_column_int64(stmt, 0), qint64(42));
            sqlite3_finalize(stmt);
            sqlite3_close(raw);
        }
        QVERIFY(!QDir(SchemaMigrations::backupDirectory(path)).exists());

        { // A step that fails: nothing changed, and the error names the backup.
            CatalogDb db(path, broken);
            QString err;
            QVERIFY(!db.upgradeAndOpenReadOnly(&err, alone));
            QVERIFY(!db.isOpen());
            const QString backup = db.migrationOutcome().backupPath;
            QVERIFY2(err.contains(brokenName) && err.contains("Nothing was changed") && !backup.isEmpty()
                         && err.contains(backup), qPrintable(err));
            QCOMPARE(dataDump(backup), dataBefore);
        }
        QCOMPARE(userVersion(path), latestVersion());
        QCOMPARE(schemaDump(path), schemaBefore);
        QCOMPARE(dataDump(path), dataBefore);

        CatalogDb db(path, next);
        QString err;
        QVERIFY2(db.upgradeAndOpenReadOnly(&err, alone), qPrintable(err));
        QCOMPARE(db.migrationOutcome().status, MigrationOutcome::Status::Migrated);
        QCOMPARE(db.migrationOutcome().fromVersion, latestVersion());
        QCOMPARE(SchemaMigrations::userVersion(db.handle()), latestVersion() + 1);
        QCOMPARE(sqlite3_exec(db.handle(), "UPDATE assets SET next_step = 8;", nullptr, nullptr, nullptr), SQLITE_READONLY);
        db.close();
        QCOMPARE(query(path, "SELECT next_step FROM assets;"), QStringList{"7"});
        QCOMPARE(dataDump(path), dataBefore);
        QCOMPARE(SchemaMigrations::listBackups(path).size(), 2); // the failed attempt's, and this one's
        QCOMPARE(dataDump(SchemaMigrations::listBackups(path).last()), dataBefore);
    }

    // While something else uses the library, a command changes nothing, stops nothing and says so (#704);
    // once another has upgraded it meanwhile, it reads.
    void commandOpenLeavesALibraryInUseAlone() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makePopulatedDatabase(path));
        const QStringList schemaBefore = schemaDump(path);
        const QStringList dataBefore = dataDump(path);
        const QString next = dir.filePath("next");
        QVERIFY(writeMigrationSet(next, -1, {{nextStepName(), kNextStep}}));
        int asked = 0;
        {
            CatalogDb db(path, next);
            QString err;
            QVERIFY(!db.upgradeAndOpenReadOnly(&err, [&] { ++asked; return QStringLiteral("something is at work"); }));
            QCOMPARE(err, QStringLiteral("something is at work"));
            QVERIFY(!db.isOpen());
            QCOMPARE(db.migrationOutcome().status, MigrationOutcome::Status::Busy);
        }
        QCOMPARE(asked, 1);
        QCOMPARE(userVersion(path), latestVersion());
        QCOMPARE(schemaDump(path), schemaBefore);
        QCOMPARE(dataDump(path), dataBefore);
        QVERIFY(!QDir(SchemaMigrations::backupDirectory(path)).exists());

        CatalogDb db(path, next);
        QString err;
        QVERIFY2(db.upgradeAndOpenReadOnly(&err, [&] {
            CatalogDb other(path, next); // the one at work upgrades it meanwhile
            return other.open() ? QStringLiteral("something is at work") : QStringLiteral("it couldn't");
        }), qPrintable(err));
        QCOMPARE(db.migrationOutcome().status, MigrationOutcome::Status::UpToDate);
        QCOMPARE(SchemaMigrations::userVersion(db.handle()), latestVersion() + 1);
        QCOMPARE(SchemaMigrations::listBackups(path).size(), 1);
    }

    void commandOpenNeverWritesANewerDatabase() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        {
            CatalogDb db(path);
            QVERIFY(db.open());
        }
        QVERIFY(execRaw(path, QByteArray("PRAGMA user_version = ") + QByteArray::number(latestVersion() + 1)));
        QVERIFY(execRaw(path, "PRAGMA wal_checkpoint(TRUNCATE);"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray before = file.readAll();
        file.close();

        CatalogDb db(path);
        QString err;
        QVERIFY(!db.upgradeAndOpenReadOnly(&err, [] { return QString(); }));
        QVERIFY2(err.contains("newer version of Chitra"), qPrintable(err));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(file.readAll() == before);
        QVERIFY(!QDir(SchemaMigrations::backupDirectory(path)).exists());
        QCOMPARE(userVersion(path), latestVersion() + 1);
    }

    void tooNewDatabaseIsNeverWritten() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        {
            CatalogDb db(path);
            QVERIFY(db.open());
        }
        QVERIFY(execRaw(path, QByteArray("PRAGMA user_version = ") + QByteArray::number(latestVersion() + 1)));
        QVERIFY(execRaw(path, "PRAGMA wal_checkpoint(TRUNCATE);"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray before = file.readAll();
        file.close();

        CatalogDb db(path);
        QString err;
        QVERIFY(!db.open(&err));
        QCOMPARE(db.migrationOutcome().status, MigrationOutcome::Status::TooNew);
        QVERIFY2(err.contains("newer version of Chitra") && err.contains("not changed"), qPrintable(err));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(file.readAll() == before);
        QVERIFY(!QDir(SchemaMigrations::backupDirectory(path)).exists());
        QCOMPARE(userVersion(path), latestVersion() + 1);
    }

    void concurrentOpensMigrateOnce() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makePopulatedDatabase(path));
        const QString next = dir.filePath("next");
        QVERIFY(writeMigrationSet(next, -1, {{nextStepName(), kNextStep}}));
        QList<QFuture<MigrationOutcome::Status>> runs;
        for (int i = 0; i < 6; ++i) { // the window and commands (#704)
            runs << QtConcurrent::run([path, next, i] {
                CatalogDb db(path, next);
                return (i % 2 ? db.upgradeAndOpenReadOnly(nullptr, [] { return QString(); }) : db.open()) ? db.migrationOutcome().status
                                                                         : MigrationOutcome::Status::Failed;
            });
        }
        int migrated = 0;
        for (auto &run : runs) {
            const MigrationOutcome::Status status = run.result();
            QVERIFY(status != MigrationOutcome::Status::Failed);
            migrated += status == MigrationOutcome::Status::Migrated;
        }
        QCOMPARE(migrated, 1);
        QCOMPARE(SchemaMigrations::listBackups(path).size(), 1);
        QCOMPARE(userVersion(path), latestVersion() + 1);
    }

    void walSwitchWaitsForAnotherWriter() {
        // A rollback-journal catalog whose RESERVED lock is held by another connection:
        // the WAL switch must wait for it instead of failing with "database is locked".
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        sqlite3 *holder = nullptr;
        QCOMPARE(sqlite3_open(path.toUtf8().constData(), &holder), SQLITE_OK);
        QVERIFY(sqlite3_exec(holder, "PRAGMA journal_mode = DELETE; CREATE TABLE held(x);"
                             " BEGIN IMMEDIATE; INSERT INTO held VALUES (1);", nullptr, nullptr, nullptr) == SQLITE_OK);
        QFuture<MigrationOutcome> run = QtConcurrent::run([path] {
            CatalogDb db(path);
            db.open();
            return db.migrationOutcome();
        });
        QThread::msleep(300);
        QVERIFY2(!run.isFinished(), "the migration gave up while another writer held the lock");
        QCOMPARE(sqlite3_exec(holder, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close(holder);
        const MigrationOutcome outcome = run.result();
        QVERIFY2(outcome.status == MigrationOutcome::Status::Migrated, qPrintable(outcome.error));
        QCOMPARE(userVersion(path), latestVersion());
    }

    void pythonRunnerProducesTheSameDatabase() {
        // Both runners must create byte-for-byte equal schemas, or the two processes
        // disagree about the catalog.
        QTemporaryDir dir;
        const QString cpp = dir.filePath("cpp.db");
        const QString py = dir.filePath("py.db");
        QString out;
        const int rc = runPythonMigrate(py, &out);
        if (rc == -2)
            QSKIP("chitra-sync's Python interpreter is not available");
        QVERIFY2(rc == 0, qPrintable(out));
        CatalogDb db(cpp);
        QVERIFY(db.open());
        db.close();
        QCOMPARE(userVersion(py), userVersion(cpp));
        QCOMPARE(schemaDump(py), schemaDump(cpp));
    }

    // Both processes open a v0.1 catalog at once: one upgrades it, after one backup.
    void pythonAndCppRaceOnTheSameFile() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makeV01Catalog(path));
        const QStringList dataBefore = dataDump(path);
        QFuture<int> python = QtConcurrent::run([path] { return runPythonMigrate(path); });
        CatalogDb db(path);
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));
        const int rc = python.result();
        if (rc == -2)
            QSKIP("chitra-sync's Python interpreter is not available");
        QCOMPARE(rc, 0);
        db.close();
        QCOMPARE(userVersion(path), latestVersion());
        QCOMPARE(SchemaMigrations::listBackups(path).size(), 1);
        QCOMPARE(dataDump(path), dataBefore);
    }
};

QTEST_GUILESS_MAIN(MigrationTests)
#include "migration_tests.moc"
