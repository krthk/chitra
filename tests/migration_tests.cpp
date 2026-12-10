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

// The schema exactly as v0.1 created it, before user_version was used.
const char *kV01Schema = R"SQL(
    CREATE TABLE sources (source_id TEXT PRIMARY KEY, kind TEXT NOT NULL, label TEXT NOT NULL,
        config_json TEXT NOT NULL DEFAULT '{}', last_opened_epoch_ms INTEGER NOT NULL DEFAULT 0);
    CREATE TABLE sync_zones (source_id TEXT NOT NULL, zone_name TEXT NOT NULL, sync_token TEXT,
        total_remote_count INTEGER NOT NULL DEFAULT 0, initial_crawl_done INTEGER NOT NULL DEFAULT 0,
        last_sync_epoch_ms INTEGER NOT NULL DEFAULT 0, %CRAWL%
        PRIMARY KEY (source_id, zone_name));
    CREATE TABLE masters (source_id TEXT NOT NULL, master_id TEXT NOT NULL, filename TEXT NOT NULL DEFAULT '',
        item_type TEXT NOT NULL DEFAULT 'image', width INTEGER NOT NULL DEFAULT 0, height INTEGER NOT NULL DEFAULT 0,
        original_checksum TEXT NOT NULL DEFAULT '', thumb_checksum TEXT NOT NULL DEFAULT '',
        medium_checksum TEXT NOT NULL DEFAULT '', resources_json TEXT NOT NULL DEFAULT '{}',
        is_deleted INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (source_id, master_id));
    CREATE TABLE assets (source_id TEXT NOT NULL, asset_id TEXT NOT NULL, zone_name TEXT NOT NULL DEFAULT '',
        master_id TEXT NOT NULL DEFAULT '', capture_epoch_ms INTEGER NOT NULL DEFAULT 0,
        tz_offset_sec INTEGER NOT NULL DEFAULT 0, local_day INTEGER NOT NULL DEFAULT 0,
        added_epoch_ms INTEGER NOT NULL DEFAULT 0, is_favorite INTEGER NOT NULL DEFAULT 0,
        is_hidden INTEGER NOT NULL DEFAULT 0, is_deleted INTEGER NOT NULL DEFAULT 0,
        is_live_photo INTEGER NOT NULL DEFAULT 0, has_adjustments INTEGER NOT NULL DEFAULT 0,
        edited_checksum TEXT NOT NULL DEFAULT '', local_path TEXT NOT NULL DEFAULT '',
        PRIMARY KEY (source_id, asset_id));
    CREATE TABLE cache_entries (cache_key TEXT NOT NULL, tier TEXT NOT NULL, rel_path TEXT NOT NULL,
        size_bytes INTEGER NOT NULL DEFAULT 0, last_access_epoch_ms INTEGER NOT NULL DEFAULT 0,
        PRIMARY KEY (cache_key, tier));
    CREATE INDEX idx_assets_active_sort ON assets (is_deleted, is_hidden, capture_epoch_ms DESC, asset_id);
    INSERT INTO sources VALUES ('icloud', 'icloud', 'iCloud Photos', '{}', 1700000000000);
    INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, initial_crawl_done)
        VALUES ('icloud', 'PrimarySync', 'tok', 2, 1);
    INSERT INTO masters (source_id, master_id, filename, item_type, thumb_checksum, medium_checksum, resources_json)
        VALUES ('icloud', 'M_img', 'IMG_1.HEIC', 'image', 't1', 'm1', '{}'),
               ('icloud', 'M_vid', 'IMG_2.MOV', 'movie', 'cs_vid_mp4', 'cs_vid_mp4',
                '{"thumb_image": {"checksum": "cs_poster_thumb"}, "medium_image": {"fileChecksum": "cs_poster_med"}}'),
               ('icloud', 'M_bad', 'IMG_3.MOV', 'movie', 'keep_t', 'keep_m', 'not json');
    INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, edited_checksum)
        VALUES ('icloud', 'A_img', 'PrimarySync', 'M_img', 1700000000000, ''),
               ('icloud', 'A_vid', 'PrimarySync', 'M_vid', 1700000001000, 'cs_vid_mp4'),
               ('icloud', 'A_bad', 'PrimarySync', 'M_bad', 1700000002000, 'old');
)SQL";

bool execRaw(const QString &path, const QByteArray &sql) {
    sqlite3 *db = nullptr;
    if (sqlite3_open(path.toUtf8().constData(), &db) != SQLITE_OK)
        return false;
    const bool ok = sqlite3_exec(db, sql.constData(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    return ok;
}

bool makeV01Database(const QString &path, bool withCrawlOffset = true) {
    QByteArray sql(kV01Schema);
    sql.replace("%CRAWL%", withCrawlOffset ? "crawl_offset INTEGER NOT NULL DEFAULT 0," : "");
    return execRaw(path, "PRAGMA journal_mode = WAL;") && execRaw(path, sql);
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
    return SchemaMigrations::load(SchemaMigrations::defaultDirectory()).size();
}

QString shareMigrations() {
    return QStringLiteral(CHITRA_SOURCE_DIR "/share/migrations");
}

// Copies the first `count` shipped migrations (all when -1) into dir, plus any extra files.
bool writeMigrationSet(const QString &dir, int count, const QMap<QString, QByteArray> &extra = {}) {
    QDir().mkpath(dir);
    const QStringList names = QDir(shareMigrations()).entryList({"*.sql"}, QDir::Files, QDir::Name);
    for (int i = 0; i < names.size() && (count < 0 || i < count); ++i)
        if (!QFile::copy(shareMigrations() + "/" + names[i], dir + "/" + names[i]))
            return false;
    for (auto it = extra.begin(); it != extra.end(); ++it) {
        QFile f(dir + "/" + it.key());
        if (!f.open(QIODevice::WriteOnly) || f.write(it.value()) != it.value().size())
            return false;
    }
    return true;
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
    }

    void loaderRejectsGapsAndBadNames() {
        QTemporaryDir dir;
        QVERIFY(writeMigrationSet(dir.path(), 1, {{"003_gap.sql", "SELECT 1;"}}));
        QString err;
        QVERIFY(SchemaMigrations::load(dir.path(), &err).isEmpty());
        QVERIFY(err.contains("without gaps"));

        QTemporaryDir bad;
        QVERIFY(writeMigrationSet(bad.path(), 1, {{"2_Bad.sql", "SELECT 1;"}}));
        QVERIFY(SchemaMigrations::load(bad.path(), &err).isEmpty());
        QVERIFY(err.contains("NNN_name.sql"));

        QCOMPARE(SchemaMigrations::parseSkipIf("-- x\n  -- skip-if: SELECT 1\nSELECT 2;\n"), QStringList{"SELECT 1"});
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
        QCOMPARE(db.migrationOutcome().skipped, QVector<int>{});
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

    void v01DatabaseAtVersionZeroIsBaselinedInPlace() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makeV01Database(path, true));
        QCOMPARE(userVersion(path), 0);

        CatalogDb db(path);
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));
        const MigrationOutcome &outcome = db.migrationOutcome();
        QCOMPARE(outcome.status, MigrationOutcome::Status::Migrated);
        QCOMPARE(outcome.skipped, QVector<int>{2}); // crawl_offset already there
        QVERIFY(QFileInfo::exists(outcome.backupPath));
        QCOMPARE(db.listSources().size(), 1);
        db.close();

        QCOMPARE(userVersion(path), latestVersion());
        // Data kept; 003 turned the legacy 'movie' rows into videos with poster checksums.
        QCOMPARE(dataDump(path), QStringList({
            "a|A_bad|M_bad|old|1700000002000|",
            "a|A_img|M_img||1700000000000|",
            "a|A_vid|M_vid|cs_poster_med|1700000001000|",
            "m|M_bad|video|keep_t|keep_m|{}",
            "m|M_img|image|t1|m1|{}",
            "m|M_vid|video|cs_poster_thumb|cs_poster_med|{}",
            "z|PrimarySync|tok|0|1|",
        }));
        // 001 filled in the index the Python side never created.
        QCOMPARE(query(path, "SELECT count(*) FROM sqlite_master WHERE name = 'idx_assets_active_localday';"),
                 QStringList{"1"});
        // The backup is the untouched version-0 database.
        QCOMPARE(userVersion(outcome.backupPath), 0);
        QCOMPARE(query(outcome.backupPath, "SELECT item_type FROM masters WHERE master_id = 'M_vid';"),
                 QStringList{"movie"});
        QCOMPARE(QFile::permissions(outcome.backupPath) & (QFile::ReadGroup | QFile::ReadOther), QFile::Permissions());
    }

    void preCrawlOffsetDatabaseGetsTheColumn() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makeV01Database(path, false));
        CatalogDb db(path);
        QVERIFY(db.open());
        QVector<int> expected;
        for (int v = 1; v <= latestVersion(); ++v)
            expected.push_back(v);
        QCOMPARE(db.migrationOutcome().applied, expected);
        db.close();
        QCOMPARE(query(path, "SELECT crawl_offset FROM sync_zones;"), QStringList{"0"});
    }

    void partiallyMigratedDatabaseRunsOnlyTheRest() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        const QString firstTwo = dir.filePath("first-two");
        QVERIFY(writeMigrationSet(firstTwo, 2));
        {
            CatalogDb db(path, firstTwo);
            QVERIFY(db.open());
            QCOMPARE(db.migrationOutcome().toVersion, 2);
        }
        QVERIFY(execRaw(path, "INSERT INTO masters (source_id, master_id, item_type) VALUES ('icloud', 'M', 'movie');"));
        QCOMPARE(userVersion(path), 2);

        CatalogDb db(path);
        QVERIFY(db.open());
        QCOMPARE(db.migrationOutcome().fromVersion, 2);
        QVector<int> expected;
        for (int v = 3; v <= latestVersion(); ++v)
            expected.push_back(v);
        QCOMPARE(db.migrationOutcome().applied, expected);
        QVERIFY(!db.migrationOutcome().backupPath.isEmpty());
        db.close();
        QCOMPARE(query(path, "SELECT item_type FROM masters;"), QStringList{"video"});
    }

    void failingMigrationRollsBackAndKeepsBackup() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makeV01Database(path));
        {
            CatalogDb db(path);
            QVERIFY(db.open());
        }
        const QStringList schemaBefore = schemaDump(path);
        const QStringList dataBefore = dataDump(path);

        // Next step changes data and adds a table before it fails; none of it may stick.
        const int nextNum = latestVersion() + 1;
        const QString brokenName = QStringLiteral("%1_broken.sql").arg(nextNum, 3, 10, QLatin1Char('0'));
        const QString guardName = QStringLiteral("%1_guard.sql").arg(nextNum, 3, 10, QLatin1Char('0'));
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

        // A failing skip-if guard also fails cleanly.
        const QString badGuard = dir.filePath("bad-guard");
        QVERIFY(writeMigrationSet(badGuard, -1, {{guardName, "-- skip-if: SELECT nope FROM nowhere\nSELECT 1;\n"}}));
        CatalogDb db(path, badGuard);
        QString err;
        QVERIFY(!db.open(&err));
        QVERIFY2(err.contains(guardName), qPrintable(err));
        QCOMPARE(userVersion(path), latestVersion());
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
        QVERIFY(makeV01Database(path));
        QList<QFuture<MigrationOutcome::Status>> runs;
        for (int i = 0; i < 6; ++i) {
            runs << QtConcurrent::run([path] {
                CatalogDb db(path);
                return db.open() ? db.migrationOutcome().status : MigrationOutcome::Status::Failed;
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
        QCOMPARE(userVersion(path), latestVersion());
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
        // Both runners on a fresh file and on a v0.1 file must end up byte-for-byte
        // equal in schema and data, or the two processes disagree about the catalog.
        QTemporaryDir dir;
        for (const bool v01 : {false, true}) {
            const QString cpp = dir.filePath(v01 ? "cpp-v01.db" : "cpp-fresh.db");
            const QString py = dir.filePath(v01 ? "py-v01.db" : "py-fresh.db");
            if (v01) {
                QVERIFY(makeV01Database(cpp, false));
                QVERIFY(makeV01Database(py, false));
            }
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
            QCOMPARE(dataDump(py), dataDump(cpp));
            QCOMPARE(SchemaMigrations::listBackups(py).size(), SchemaMigrations::listBackups(cpp).size());
        }
    }

    void pythonAndCppRaceOnTheSameFile() {
        QTemporaryDir dir;
        const QString path = dir.filePath("catalog.db");
        QVERIFY(makeV01Database(path));
        QFuture<int> python = QtConcurrent::run([path] { return runPythonMigrate(path); });
        CatalogDb db(path);
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));
        const int rc = python.result();
        if (rc == -2)
            QSKIP("chitra-sync's Python interpreter is not available");
        QCOMPARE(rc, 0);
        QCOMPARE(userVersion(path), latestVersion());
        QCOMPARE(SchemaMigrations::listBackups(path).size(), 1);
    }
};

QTEST_GUILESS_MAIN(MigrationTests)
#include "migration_tests.moc"
