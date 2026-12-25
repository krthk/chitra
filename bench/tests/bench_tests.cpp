// Tests for the bench fixture generator (F0.1): deterministic output, a
// realistic mix, and a library the real Backend loads with every thumbnail
// resolvable from the pooled cache.

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QtTest>

#include <sqlite3.h>

#include "backend.h"
#include "cachemanager.h"
#include "catalogdb.h"
#include "filepicker.h"
#include "fixture.h"

namespace {

class NullFilePicker : public chitra::FilePicker {
    Q_OBJECT
public:
    using chitra::FilePicker::FilePicker;
    void pickDirectory(const QString &) override { emit cancelled(); }
    void saveFile(const QString &, const QString &) override { emit cancelled(); }
    void openFiles(const QString &) override { emit cancelled(); }
};

chitra::bench::FixtureStats generate(const QTemporaryDir &dir, int count, quint64 seed = chitra::bench::kDefaultSeed) {
    chitra::bench::FixtureOptions opts;
    opts.assetCount = count;
    opts.seed = seed;
    opts.dataDir = dir.filePath(QStringLiteral("data"));
    opts.cacheDir = dir.filePath(QStringLiteral("cache"));
    opts.thumbVariantsPerAspect = 2; // keep the test quick
    chitra::bench::FixtureStats stats;
    QString err;
    if (!chitra::bench::generateFixture(opts, &stats, &err))
        qWarning("generateFixture: %s", qPrintable(err));
    return stats;
}

QList<QVariantList> query(const QString &dbPath, const char *sql) {
    QList<QVariantList> rows;
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(dbPath.toUtf8().constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return rows;
    }
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            QVariantList row;
            for (int i = 0; i < sqlite3_column_count(stmt); ++i) {
                if (sqlite3_column_type(stmt, i) == SQLITE_INTEGER)
                    row << sqlite3_column_int64(stmt, i);
                else
                    row << QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, i)));
            }
            rows << row;
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return rows;
}

} // namespace

class BenchTests : public QObject {
    Q_OBJECT

private slots:
    void generatorIsDeterministic() {
        QTemporaryDir a, b, c;
        const auto sa = generate(a, 3000);
        const auto sb = generate(b, 3000);
        const auto sc = generate(c, 3000, 42);
        QCOMPARE(sa.assets, 3000);
        QVERIFY(!sa.contentHash.isEmpty());
        QCOMPARE(sa.contentHash, sb.contentHash);
        QCOMPARE(sa.toJson(), sb.toJson());
        QVERIFY(sa.contentHash != sc.contentHash);

        // Same rows on disk too, not just the same hash.
        const char *sql = "SELECT asset_id, zone_name, capture_epoch_ms, local_day FROM assets ORDER BY asset_id";
        QCOMPARE(query(a.filePath("data/catalog.db"), sql), query(b.filePath("data/catalog.db"), sql));
    }

    void generatorProducesRealisticMix() {
        QTemporaryDir dir;
        const auto s = generate(dir, 20000);
        QCOMPARE(s.assets, 20000);
        QVERIFY2(s.videos > 20000 * 0.06 && s.videos < 20000 * 0.10, qPrintable(QString::number(s.videos)));
        QVERIFY(s.livePhotos > 20000 * 0.15);
        QVERIFY(s.shared > 20000 * 0.05 && s.shared < 20000 * 0.30);
        QVERIFY(s.favorites > 0 && s.edited > 0 && s.hidden > 0 && s.deleted > 0);
        QCOMPARE(s.visible, 20000 - int(query(dir.filePath("data/catalog.db"),
                                              "SELECT COUNT(*) FROM assets WHERE is_hidden = 1 OR is_deleted = 1")
                                            .value(0).value(0).toLongLong()));
        QVERIFY2(s.maxCaptureMs - s.minCaptureMs > 10LL * 365 * 86400000, "dates should span a decade");
        QVERIFY(s.days > 500);

        const QString db = dir.filePath("data/catalog.db");
        const auto zones = query(db, "SELECT DISTINCT zone_name FROM assets WHERE source_id = 'icloud' ORDER BY zone_name");
        QCOMPARE(zones.size(), 2);
        QCOMPARE(zones[0][0].toString(), QStringLiteral("PrimarySync"));
        QVERIFY(zones[1][0].toString().startsWith(QLatin1String("SharedSync-")));
        QVERIFY(query(db, "SELECT COUNT(DISTINCT width || 'x' || height) FROM masters").value(0).value(0).toInt() >= 6);
        QCOMPARE(query(db, "SELECT COUNT(*) FROM masters WHERE source_id = 'icloud' AND item_type = 'video'").value(0).value(0).toInt(), s.videos);
        // Every video has a runtime (the grid badge shows it), photos none.
        QCOMPARE(query(db, "SELECT COUNT(*) FROM assets a JOIN masters m ON m.source_id = a.source_id "
                           "AND m.master_id = a.master_id WHERE (m.item_type = 'video') != (a.duration_ms > 0)")
                     .value(0).value(0).toInt(), 0);
        // Every asset has its own thumbnail row; the files behind them are a small pool.
        QCOMPARE(query(db, "SELECT COUNT(*) FROM cache_entries WHERE tier = 'thumb'").value(0).value(0).toInt(),
                 20000 + s.sharedAlbumAssets);
        QCOMPARE(query(db, "SELECT COUNT(DISTINCT rel_path) FROM cache_entries WHERE tier = 'thumb'").value(0).value(0).toInt(),
                 s.thumbPoolFiles);
        QCOMPARE(s.displayEntries, 256);

        // Albums (v2): 24 user albums (3 in a folder) and 3 shared albums whose photos
        // live in their own source; every membership points at a visible photo.
        QCOMPARE(s.albums, 27);
        QCOMPARE(query(db, "SELECT COUNT(*) FROM albums WHERE kind = 'folder'").value(0).value(0).toInt(), 1);
        QCOMPARE(query(db, "SELECT COUNT(*) FROM albums WHERE parent_id = 'bench-folder'").value(0).value(0).toInt(), 3);
        QCOMPARE(query(db, "SELECT COUNT(*) FROM album_assets").value(0).value(0).toInt(), s.albumMemberships);
        QCOMPARE(query(db, "SELECT COUNT(*) FROM album_assets aa JOIN assets a ON a.source_id = aa.source_id "
                           "AND a.asset_id = aa.asset_id WHERE a.is_hidden = 0 AND a.is_deleted = 0")
                     .value(0).value(0).toInt(), s.albumMemberships);
        QCOMPARE(query(db, "SELECT COUNT(*) FROM assets WHERE source_id = 'icloud_shared'").value(0).value(0).toInt(),
                 s.sharedAlbumAssets);
        QVERIFY(query(db, "SELECT MAX(item_count) FROM albums").value(0).value(0).toInt() > 10000);
    }

    void localDayMatchesCaptureTimezone() {
        QTemporaryDir dir;
        generate(dir, 2000);
        const auto rows = query(dir.filePath("data/catalog.db"),
                                "SELECT capture_epoch_ms, tz_offset_sec, local_day FROM assets WHERE source_id = 'icloud'");
        QCOMPARE(rows.size(), 2000);
        QSet<qint64> offsets;
        for (const QVariantList &r : rows) {
            const QDateTime local = QDateTime::fromMSecsSinceEpoch(r[0].toLongLong(),
                                                                   QTimeZone::fromSecondsAheadOfUtc(r[1].toInt()));
            const QDate d = local.date();
            QCOMPARE(r[2].toLongLong(), qint64(d.year() * 10000 + d.month() * 100 + d.day()));
            offsets.insert(r[1].toLongLong());
        }
        QVERIFY(offsets.size() >= 2);
    }

    void refusesToOverwrite() {
        QTemporaryDir dir;
        generate(dir, 100);
        chitra::bench::FixtureOptions opts;
        opts.assetCount = 100;
        opts.dataDir = dir.filePath(QStringLiteral("data"));
        opts.cacheDir = dir.filePath(QStringLiteral("cache"));
        QString err;
        QVERIFY(!chitra::bench::generateFixture(opts, nullptr, &err));
        QVERIFY(err.contains(QLatin1String("already exists")));
    }

    void backendLoadsFixtureWithCachedImages() {
        QTemporaryDir dir;
        const auto s = generate(dir, 2000);

        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath(QStringLiteral("data"));
        opts.cacheDir = dir.filePath(QStringLiteral("cache"));
        opts.sessionDir = dir.filePath(QStringLiteral("session"));
        opts.autoStartICloud = false;
        chitra::Backend backend(opts, new NullFilePicker);
        QCOMPARE(backend.totalCount(), s.visible);

        // The newest rows arrive with the window; the rest stream in behind them (F0.8).
        QTRY_COMPARE(backend.rowModel()->loadedCount(), s.visible);
        QVector<chitra::LightAsset> assets;
        for (int i = 0; i < backend.totalCount(); ++i)
            assets.push_back(backend.rowModel()->assetDetail(i));
        int videos = 0, shared = 0;
        for (const chitra::LightAsset &a : assets) {
            QVERIFY(!a.thumbChecksum.isEmpty());
            const QString thumb = backend.cacheManager()->lookupPath(a.thumbChecksum, chitra::CacheTier::Thumb, false);
            QVERIFY2(QFileInfo::exists(thumb), qPrintable(a.compositeKey()));
            videos += a.isVideo();
            shared += a.isShared();
        }
        QVERIFY(videos > 0 && shared > 0);
        QVERIFY(!chitra::CacheManager::decodeImage(
                     backend.cacheManager()->lookupPath(assets.first().thumbChecksum, chitra::CacheTier::Thumb, false),
                     QSize(200, 200)).isNull());

        // The newest assets, which the bench steps through in the viewer, have a cached display image.
        for (int i = 0; i < 40; ++i) {
            const auto stored = backend.database()->getAsset(assets.at(i).sourceId, assets.at(i).assetId);
            QVERIFY2(stored.has_value(), qPrintable(assets.at(i).compositeKey()));
            const QString key = stored->editedChecksum.isEmpty() ? stored->compositeKey() : stored->editedChecksum;
            QVERIFY2(!backend.cacheManager()->lookupPath(key, chitra::CacheTier::Display, false).isEmpty(),
                     qPrintable(stored->compositeKey()));
        }

        // The sidebar lists the folder, its albums and the shared albums; the shared
        // photos stay out of the library, and an album opens to exactly its members.
        QTRY_COMPARE(backend.userAlbums().size(), 25);
        QCOMPARE(backend.sharedAlbums().size(), 3);
        const QVariantMap shared0 = backend.sharedAlbums().first().toMap();
        backend.openAlbum(shared0.value(QStringLiteral("sourceId")).toString(),
                          shared0.value(QStringLiteral("albumId")).toString());
        QTRY_COMPARE(backend.totalCount(), shared0.value(QStringLiteral("itemCount")).toInt());
        QVERIFY(backend.totalCount() > 0);
    }
};

QTEST_MAIN(BenchTests)
#include "bench_tests.moc"
