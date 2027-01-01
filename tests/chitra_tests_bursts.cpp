// Core tests: bursts (#29), whose frames the sidecar folds under their top photo (assets.is_hidden = 2).
#include "chitra_test_support.h"

#include "burstcontroller.h"
#include "cachemanager.h"
#include "inforeader.h"

using namespace chitra_test;

namespace {

const chitra::Library kLibraries[] = {chitra::Library::Both, chitra::Library::Personal, chitra::Library::Shared};

// Newest first in grid order, a minute apart. One burst is in both libraries, as two zones can each have it.
bool seedBursts(const QString &dataDir) {
    QDir().mkpath(dataDir);
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0})
        || !db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}))
        return false;
    QVector<chitra::LightAsset> assets;
    for (const char *id : {"plain", "gone-3", "gone-2", "gone-1", "pair-2", "pair-1", "fav-hidden", "fav-3", "fav-2", "fav-1", "ours-2",
                           "ours-1", "mine-4", "mine-3", "mine-2", "mine-1"}) {
        const qint64 n = 100 - assets.size();
        auto a = fixtures::asset(id, QString(id) + ".jpg", n > 90 ? 20260602 : 20260601, 1780272000000LL + n * 60000);
        a.thumbChecksum = "t-" + a.assetId;
        a.addedEpochMs = 1000;
        assets << a;
    }
    return fixtures::seedAssets(db, "icloud", assets)
        && fixtures::seedAssets(db, "icloud_shared", {fixtures::asset("theirs", "theirs.jpg", 20260601, 1, chitra::FlagNone, "icloud_shared")})
        && execSql(db.dbPath(),
            "UPDATE assets SET media_kinds = 64 WHERE asset_id != 'plain';"
            "UPDATE assets SET media_kinds = 66 WHERE asset_id LIKE 'mine%';" // Live Photos too
            "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 'ours%';"
            "UPDATE assets SET burst_id = 'one' WHERE asset_id LIKE 'mine%' OR asset_id LIKE 'ours%' OR asset_id = 'theirs';"
            "UPDATE assets SET burst_id = 'fav' WHERE asset_id LIKE 'fav%';"
            "UPDATE assets SET burst_id = 'pair' WHERE asset_id LIKE 'pair%';"
            "UPDATE assets SET burst_id = 'gone', is_deleted = 1, in_recently_deleted = 1, expunge_epoch_ms = 99 WHERE asset_id LIKE 'gone%';"
            "UPDATE assets SET is_hidden = 2 WHERE asset_id IN ('mine-1', 'mine-3', 'mine-4', 'ours-2', 'fav-1', 'gone-1', 'theirs');"
            "UPDATE assets SET is_hidden = 1 WHERE asset_id IN ('fav-hidden', 'gone-3');"
            "UPDATE assets SET is_favorite = 1 WHERE asset_id = 'fav-2';"
            "UPDATE assets SET burst_top = 1 WHERE asset_id IN ('mine-2', 'ours-1', 'fav-3', 'pair-1', 'fav-hidden', 'gone-2');"
            "INSERT INTO albums (source_id, album_id, zone_name, kind, title, cover_asset_id) VALUES ('icloud', 'A', 'PrimarySync', 'album', 'Trip', 'mine-1');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A', 'plain'), ('icloud', 'A', 'mine-1'),"
            "  ('icloud', 'A', 'mine-2'), ('icloud', 'A', 'ours-2'), ('icloud', 'A', 'fav-hidden'), ('icloud', 'A', 'gone-1');"
            "INSERT INTO pending_deletions (source_id, asset_id, held) VALUES ('icloud', 'mine-3', 1), ('icloud', 'plain', 1);");
}

// How SQLite runs the statements that `read` runs on this connection.
QString plansOf(const chitra::CatalogDb &db, const std::function<void()> &read) {
    QByteArrayList statements;
    sqlite3_trace_v2(db.handle(), SQLITE_TRACE_STMT, [](unsigned, void *to, void *stmt, void *) {
        static_cast<QByteArrayList *>(to)->append(sqlite3_sql(static_cast<sqlite3_stmt *>(stmt)));
        return 0;
    }, &statements);
    read();
    sqlite3_trace_v2(db.handle(), 0, nullptr, nullptr);
    QStringList steps;
    for (const QByteArray &sql : std::as_const(statements)) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db.handle(), ("EXPLAIN QUERY PLAN " + sql).constData(), -1, &stmt, nullptr) != SQLITE_OK)
            steps << sqlite3_errmsg(db.handle());
        while (stmt && sqlite3_step(stmt) == SQLITE_ROW)
            steps << QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 3)));
        sqlite3_finalize(stmt);
    }
    return steps.join('\n');
}

// A controller over a burst of ten, b-0 to b-9 with top photo b-4, of which no thumbnail is on disk; what it asks for.
struct Stack {
    QTemporaryDir dir;
    std::unique_ptr<chitra::CatalogDb> db;
    std::unique_ptr<chitra::CacheManager> cache;
    QThreadPool pool;
    QStringList asked, cancelled;
    bool whole = false; // the view is Bursts
    std::unique_ptr<chitra::BurstController> burst;

    bool open() {
        QVector<chitra::LightAsset> assets;
        for (int i = 9; i >= 0; --i)
            assets << fixtures::asset(QStringLiteral("b-%1").arg(i), QStringLiteral("b-%1.jpg").arg(i), 20260601, 1780272000000LL + i * 1000);
        assets << fixtures::asset("plain", "plain.jpg", 20260601, 1780271000000LL);
        db = std::make_unique<chitra::CatalogDb>(dir.filePath("catalog.db"));
        if (!db->open() || !db->upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}) || !fixtures::seedAssets(*db, "icloud", assets)
            || !sql("UPDATE assets SET burst_id = 'b', media_kinds = 64, is_hidden = 2 WHERE asset_id LIKE 'b-%';"
                    "UPDATE assets SET burst_top = 1, is_hidden = 0 WHERE asset_id = 'b-4';"))
            return false;
        cache = std::make_unique<chitra::CacheManager>(db.get(), dir.filePath("cache"));
        pool.setMaxThreadCount(1);
        burst = std::make_unique<chitra::BurstController>(&pool, db.get(), cache.get(), chitra::BurstController::Hooks{
            [this](const chitra::LightAsset &a) { asked << a.assetId; },
            [this](const chitra::LightAsset &a) { cancelled << a.assetId; }, [](const QString &) {}, [this] { return whole; }});
        burst->setRestMs(0);
        return true;
    }
    bool sql(const QByteArray &statements) { return execSql(dir.filePath("catalog.db"), statements); }
    // Everything that was read has been handed over, and a rest of no time is over.
    void answer() {
        pool.waitForDone();
        for (int i = 0; i < 3; ++i)
            QCoreApplication::processEvents();
        QTest::qWait(1);
    }
    QString shown() const {
        const auto frame = burst->frameOnShow();
        return frame ? frame->assetId : burst->count() > 0 ? QString("top") : QString("none");
    }
    QStringList strip() const {
        QStringList ids;
        for (int i = 0; i < burst->frames()->rowCount(); ++i)
            ids << burst->frames()->data(burst->frames()->index(i, 0), chitra::BurstFrames::KeyRole).toString().section('|', 1);
        return ids;
    }
};

const QString kTop = "icloud|b-4";

} // namespace

class BurstTests : public ChitraTestBase {
    Q_OBJECT
private slots:
    // Which frames each view shows, and that each library's counts are of what the view loads.
    void framesAreInTheViewsTheyBelongTo() {
        QTemporaryDir dir;
        QVERIFY(seedBursts(dir.path()));
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        const auto rows = [&](const chitra::CatalogFilter &filter, qint64 after = -1) {
            QStringList ids;
            if (!db.streamGridAssets(filter, after, [&](const chitra::GridAssetRow &row) {
                    ids << QString::fromUtf8(row.assetId);
                    return true;
                }))
                ids << "failed";
            return ids;
        };
        chitra::CatalogFilter all, favorites, recent, live, bursts, source, album, deleted, held, day, later, added, found;
        favorites.favoritesOnly = true;
        recent.addedSinceMs = 1;
        live.mediaKinds = chitra::MediaLive;
        bursts.mediaKinds = chitra::MediaBurst;
        source = bursts;
        source.sourceId = "icloud";
        album.albumSourceId = "icloud";
        album.albumId = "A";
        deleted.deletedOnly = true;
        held.heldDeletionsOnly = true;
        day = bursts; // a search for the bursts of a day, or of late, has one tile for each too
        day.firstDay = day.lastDay = 20260601;
        later = bursts;
        later.firstDay = 20260602;
        added = bursts;
        added.addedSinceMs = 1;
        auto hits = std::make_shared<chitra::SearchHits>();
        for (const char *id : {"mine-1", "mine-2", "plain"})
            hits->keys.add("icloud", id);
        found.hits = hits;
        const QStringList tops{"plain", "pair-2", "pair-1", "fav-3", "fav-2", "ours-1", "mine-2"};
        const QStringList ofEachBurst{"pair-1", "fav-3", "ours-1", "mine-2"};
        struct View { const char *name; chitra::CatalogFilter filter; QStringList ids; };
        const QVector<View> views{
            {"all", all, tops},
            {"favorites", favorites, {"fav-2"}},
            {"recent", recent, tops},
            {"live", live, {"mine-2"}},
            {"bursts", bursts, ofEachBurst},
            {"bursts of iCloud", source, ofEachBurst},
            {"album", album, {"plain", "ours-2", "mine-2", "mine-1"}},
            {"deleted", deleted, {"gone-2", "gone-1"}},
            {"held", held, {"plain", "mine-3"}},
            {"bursts of a day", day, {"ours-1", "mine-2"}},
            {"bursts from a day on", later, {"pair-1", "fav-3"}},
            {"bursts added of late", added, ofEachBurst},
            {"search", found, {"plain", "mine-2"}},
        };
        QCOMPARE(db.countAssets(), int(tops.size()));
        for (const chitra::Library library : kLibraries) {
            for (View view : views) {
                view.filter.library = library;
                QStringList want = view.ids;
                want.removeIf([&](const QString &id) { // the review of held deletions is of both
                    return !view.filter.heldDeletionsOnly && library != chitra::Library::Both
                        && id.startsWith("ours") != (library == chitra::Library::Shared);
                });
                const QByteArray at = QByteArray(view.name) + " in library " + QByteArray::number(int(library));
                QVERIFY2(rows(view.filter) == want, at + ": " + rows(view.filter).join(' ').toUtf8());
                QVERIFY2(rows(view.filter, 0) == want, at); // as the rows added since
                if (view.filter.hits)
                    continue;
                QVERIFY2(db.countAssetsForFilter(view.filter) == want.size(), at);
                int inDays = 0, last = 99999999;
                for (const auto &[localDay, count] : db.loadDayCounts(view.filter)) {
                    QVERIFY2(localDay < last && count > 0, at);
                    last = localDay;
                    inDays += count;
                }
                QVERIFY2(inDays == want.size(), at);
                if (QByteArray(view.name) == "bursts")
                    QVERIFY2(db.countMediaKinds(library).value(6) == want.size(), at);
                if (view.filter.mediaKinds == chitra::MediaLive)
                    QVERIFY2(db.countMediaKinds(library).value(1) == want.size(), at);
                if (view.filter.isAlbum()) {
                    const chitra::AlbumInfo listed = db.listAlbums("icloud", library).value(0);
                    QVERIFY2(listed.itemCount == want.size(), at);
                    QCOMPARE(listed.coverAssetId, QString("mine-1")); // a folded frame, which the album shows
                }
            }
        }
        // One taken over midnight is in the day of its top photo alone.
        QVERIFY(execSql(db.dbPath(), "UPDATE assets SET local_day = 20260603 WHERE asset_id = 'pair-2';"));
        QCOMPARE(db.loadDayCounts(bursts), (QVector<QPair<int, int>>{{20260602, 2}, {20260601, 2}}));
        // A burst from before its frames were read has no id yet, and shows all the same.
        QVERIFY(execSql(db.dbPath(), "UPDATE assets SET media_kinds = 64 WHERE asset_id = 'plain';"));
        QCOMPARE(rows(bursts), QStringList{"plain"} + ofEachBurst);
        QCOMPARE(db.countAssetsForFilter(bursts), 5);
        QCOMPARE(db.countMediaKinds().value(6), 5);
        const QHash<QString, qint64> expiry = db.loadDeletedExpiry();
        QCOMPARE(QSet<QString>(expiry.keyBegin(), expiry.keyEnd()), (QSet<QString>{"icloud|gone-1", "icloud|gone-2"}));
    }

    void burstCountsAndFrames() {
        QTemporaryDir dir;
        QVERIFY(seedBursts(dir.path()));
        const QString dbPath = dir.filePath("catalog.db");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        using Counts = QHash<QString, int>;
        // Not "pair", of which nothing is folded, nor what has no top photo on screen. The favorite has its own tile.
        QCOMPARE(db.loadBurstCounts().folded, (Counts{{"icloud|mine-2", 4}, {"icloud|ours-1", 2}, {"icloud|fav-3", 2}}));
        // In Bursts they are in it, folded or not. What is hidden in iCloud, or deleted, never is.
        QCOMPARE(db.loadBurstCounts().whole, (Counts{{"icloud|mine-2", 4}, {"icloud|ours-1", 2}, {"icloud|fav-3", 3}, {"icloud|pair-1", 2}}));

        const auto frames = [&](const char *id, const char *source = "icloud", bool whole = false) {
            QStringList ids;
            for (const chitra::LightAsset &a : db.loadBurstFrames(source, id, whole))
                ids << a.assetId;
            return ids;
        };
        const QStringList mine{"mine-1", "mine-2", "mine-3", "mine-4"};
        QCOMPARE(frames("mine-2"), mine);
        QCOMPARE(frames("ours-1"), (QStringList{"ours-1", "ours-2"}));
        QCOMPARE(frames("fav-3"), (QStringList{"fav-1", "fav-3"}));
        QCOMPARE(frames("mine-2", "icloud", true), mine);
        QCOMPARE(frames("fav-3", "icloud", true), (QStringList{"fav-1", "fav-2", "fav-3"}));
        QCOMPARE(frames("pair-1", "icloud", true), (QStringList{"pair-1", "pair-2"}));
        for (const char *noTop : {"mine-4", "fav-1", "fav-2", "fav-hidden", "gone-2", "plain", "unknown"}) {
            QCOMPARE(frames(noTop), QStringList());
            QCOMPARE(frames(noTop, "icloud", true), QStringList());
        }
        QCOMPARE(frames("theirs", "icloud_shared"), QStringList());
        // One that iCloud doesn't count as the burst's is a photo by itself, in Bursts as elsewhere.
        QVERIFY(execSql(dbPath, "UPDATE assets SET burst_id = 'pair' WHERE asset_id = 'plain';"));
        QCOMPARE(db.loadBurstCounts().whole.value("icloud|pair-1"), 2);
        QCOMPARE(frames("pair-1", "icloud", true), (QStringList{"pair-1", "pair-2"}));
        QVERIFY(execSql(dbPath, "UPDATE assets SET capture_epoch_ms = 5 WHERE asset_id LIKE 'mine%';")); // the same second
        QCOMPARE(frames("mine-2"), mine);
        QCOMPARE(db.loadBurstFrames("icloud", "mine-2", false).value(0).thumbChecksum, QString("t-mine-1"));

        // Another becomes the top photo, and the others but one get tiles of their own.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 0, burst_top = asset_id = 'mine-3' WHERE asset_id LIKE 'mine%' AND asset_id != 'mine-4';"));
        QCOMPARE(db.loadBurstCounts().folded, (Counts{{"icloud|mine-3", 2}, {"icloud|ours-1", 2}, {"icloud|fav-3", 2}}));
        QCOMPARE(frames("mine-3"), (QStringList{"mine-3", "mine-4"}));
        QCOMPARE(frames("mine-2"), QStringList());

        // One frame deleted and one hidden in iCloud count no more; once nothing is folded, it's no stack.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'mine-1'; UPDATE assets SET is_hidden = 1 WHERE asset_id = 'mine-3';"
                                "UPDATE assets SET burst_top = 1 WHERE asset_id = 'mine-2';"));
        QCOMPARE(db.loadBurstCounts().folded.value("icloud|mine-2"), 2);
        QCOMPARE(frames("mine-2"), (QStringList{"mine-2", "mine-4"}));
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 0 WHERE asset_id = 'mine-4';"));
        QCOMPARE(db.loadBurstCounts().folded, (Counts{{"icloud|ours-1", 2}, {"icloud|fav-3", 2}}));
        QCOMPARE(db.loadBurstCounts().whole.value("icloud|mine-2"), 2);
    }

    // Every read for bursts goes by their index, and no other view is read another way for them.
    void burstReadsUseTheirIndex() {
        QTemporaryDir dir;
        QVERIFY(seedBursts(dir.path()));
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CatalogFilter all, bursts, album, deleted;
        bursts.mediaKinds = chitra::MediaBurst;
        album.albumSourceId = "icloud";
        album.albumId = "A";
        deleted.deletedOnly = true;
        const auto stream = [&](const chitra::CatalogFilter &filter, qint64 after) {
            return plansOf(db, [&, after] { db.streamGridAssets(filter, after, [](const chitra::GridAssetRow &) { return true; }); });
        };

        const QString counts = plansOf(db, [&] { db.loadBurstCounts(); });
        QVERIFY2(counts.contains("SCAN a USING INDEX idx_assets_burst"), qPrintable(counts));
        const QString frames = plansOf(db, [&] { db.loadBurstFrames("icloud", "mine-2", true); });
        QVERIFY2(frames.contains("SEARCH a USING INDEX idx_assets_burst (burst_id=?)"), qPrintable(frames));
        const QString kinds = plansOf(db, [&] { db.countMediaKinds(); });
        QVERIFY2(kinds.contains("idx_assets_media_kinds") && kinds.contains("idx_assets_burst"), qPrintable(kinds));
        for (const chitra::Library library : kLibraries) {
            bursts.library = library;
            const QString count = plansOf(db, [&] { db.countAssetsForFilter(bursts); db.loadDayCounts(bursts); });
            QCOMPARE(count.count("idx_assets_burst"), 2);
            QVERIFY2(!count.contains(QRegularExpression("SCAN assets(\\n|$)")), qPrintable(count));
        }
        const QString added = stream(bursts, 5);
        QVERIFY2(added.contains("SEARCH a USING INTEGER PRIMARY KEY (rowid>?)"), qPrintable(added));

        const QString grid = stream(all, -1);
        QVERIFY2(grid.contains("idx_assets_active_localday (is_deleted=? AND is_hidden=?)") && !grid.contains("B-TREE"), qPrintable(grid));
        const QString members = plansOf(db, [&] { db.countAssetsForFilter(album); db.loadDayCounts(album); db.listAlbums(); }) + stream(album, -1);
        QCOMPARE(members.count("SEARCH a USING"), 4);
        QCOMPARE(members.count(QRegularExpression("SEARCH a USING (COVERING )?INDEX sqlite_autoindex_assets_1 \\(source_id=\\? AND asset_id=\\?\\)")), 4);
        const QString trash = stream(deleted, -1) + plansOf(db, [&] { db.loadDeletedExpiry(); });
        QCOMPARE(trash.count("idx_assets_recently_deleted"), 2);
    }

    // A folded frame is a photo like another to whoever names it: one in an album is opened, copied and exported
    // from there. One hidden in iCloud stays refused. Only a search finds the bursts by their top photos.
    void aFoldedFrameCanBeAskedFor() {
        QTemporaryDir dir;
        QVERIFY(seedBursts(dir.path()));
        const QString picture = dir.filePath("a.jpg");
        QVERIFY(writeTestImage(picture, Qt::red));
        QFile in(picture);
        QVERIFY(in.open(QIODevice::ReadOnly));
        const QString cacheDir = dir.filePath("cache");
        {
            chitra::CatalogDb db(dir.filePath("catalog.db"));
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, cacheDir);
            QVERIFY(!cache.storeBytes("t-mine-1", chitra::CacheTier::Thumb, "jpg", in.readAll()).isEmpty());
            QVERIFY(db.mayLeaveApp("icloud", "mine-1"));
            QVERIFY(!db.mayLeaveApp("icloud", "fav-hidden"));
            QVERIFY(!db.mayLeaveApp("icloud", "gone-1"));
            QCOMPARE(db.albumCandidates({"mine-1"}).value(0).problem, QString());
            QCOMPARE(db.getAsset("icloud", "mine-1").value_or(chitra::LightAsset()).thumbChecksum, QString("t-mine-1"));
            chitra::InfoReader info(dir.path(), cacheDir);
            const auto photo = info.photo(*db.getAsset("icloud", "mine-1"), chitra::Library::Both, true);
            QCOMPARE(photo.albums.size(), 1);
            QVERIFY(photo.albums[0].cover.contains("mine-1"));
            QVERIFY(photo.hadThumbnail);
        }
        chitra::query::Catalog catalog(dir.path(), cacheDir);
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        QStringList known;
        for (const QJsonValue &asset : catalog.info({"mine-1", "mine-2", "fav-hidden", "gone-1"}, false, &error).value("assets").toArray()) {
            if (asset.toObject().value("found").toBool())
                known << asset.toObject().value("id").toString();
        }
        QCOMPARE(known, (QStringList{"mine-1", "mine-2"}));
        QVERIFY(catalog.find("mine-1", {chitra::CacheTier::Thumb}, &error).path.endsWith(".jpg"));
        QCOMPARE(catalog.find("fav-hidden", {chitra::CacheTier::Thumb}, &error).source, QString());
        QCOMPARE(catalog.visible({"icloud|mine-1", "icloud|fav-hidden"}, chitra::Library::Both, &error), QSet<QString>{"icloud|mine-1"});

        const auto found = [&](const chitra::query::Filters &filters) {
            QStringList ids;
            for (const QJsonValue &asset : catalog.search(filters, {}, &error).value("assets").toArray())
                ids << asset.toObject().value("id").toString();
            return ids;
        };
        chitra::query::Filters kind, album;
        kind.kind = "burst";
        album.album = "Trip";
        QCOMPARE(found(kind), (QStringList{"pair-2", "pair-1", "fav-3", "fav-2", "ours-1", "mine-2"}));
        QCOMPARE(found(album), (QStringList{"plain", "mine-2"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    void tilesTellTheirStack() {
        chitra::PhotoRowModel model;
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        QVERIFY(model.setAssets({fixtures::asset("a", "a.jpg", 20260602, 2), fixtures::asset("b", "b.jpg", 20260602, 1)}));
        const auto counts = [&] {
            QVector<int> out;
            for (const QVariant &tile : model.data(model.index(1), chitra::PhotoRowModel::RowTilesRole).toList())
                out << tile.value<chitra::GridTile>().burstCount;
            return out;
        };
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged), reset(&model, &QAbstractItemModel::modelReset);
        QSignalSpy assets(&model, &chitra::PhotoRowModel::assetsChanged);
        model.setBurstCounts({});
        QCOMPARE(changed.size(), 0);
        QCOMPARE(counts(), QVector<int>({0, 0}));
        model.setBurstCounts({{"icloud|b", 12}, {"icloud|elsewhere", 3}});
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.first().at(0).toModelIndex(), model.index(0));
        QCOMPARE(changed.first().at(1).toModelIndex(), model.index(model.rowCount() - 1));
        QCOMPARE(changed.first().at(2).value<QList<int>>(), QList<int>{chitra::PhotoRowModel::RowTilesRole});
        QCOMPARE(counts(), QVector<int>({0, 12}));
        model.setBurstCounts({{"icloud|elsewhere", 3}, {"icloud|b", 12}});
        QCOMPARE(changed.size(), 1);
        model.setBurstCounts({});
        QCOMPARE(changed.size(), 2);
        QCOMPARE(counts(), QVector<int>({0, 0}));
        QCOMPARE(reset.size(), 0);
        QCOMPARE(assets.size(), 0);
    }

    // A stack has its count only where its frames are folded.
    void stacksAreCountedOnlyWhereTheyAreFolded() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(seedBursts(opts.dataDir));
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.allCount(), 7);
        const auto tiles = [&] {
            QStringList out;
            const chitra::PhotoRowModel &model = *backend.rowModel();
            for (int row = 0; row < model.rowCount(); ++row) {
                for (const QVariant &value : model.data(model.index(row), chitra::PhotoRowModel::RowTilesRole).toList()) {
                    const auto tile = value.value<chitra::GridTile>();
                    out << tile.compositeKey.section('|', 1) + (tile.burstCount > 0 ? QStringLiteral(" x%1").arg(tile.burstCount) : QString());
                }
            }
            return out;
        };
        const QStringList all{"plain", "pair-2", "pair-1", "fav-3 x2", "fav-2", "ours-1 x2", "mine-2 x4"};
        QTRY_COMPARE(tiles(), all);
        QCOMPARE(backend.mediaKindCounts().value(6).toInt(), 4);
        backend.setView("bursts");
        QTRY_COMPARE(tiles(), (QStringList{"pair-1 x2", "fav-3 x3", "ours-1 x2", "mine-2 x4"}));
        backend.setView("live");
        QTRY_COMPARE(tiles(), QStringList{"mine-2 x4"});
        backend.setView("deleted");
        QTRY_COMPARE(tiles(), (QStringList{"gone-2", "gone-1"}));
        backend.setView("favorites");
        QTRY_COMPARE(tiles(), QStringList{"fav-2"});
        backend.openAlbum("icloud", "A");
        QTRY_COMPARE(tiles(), (QStringList{"plain", "ours-2", "mine-2", "mine-1"}));
        backend.setView("all");
        QTRY_COMPARE(tiles(), all);
        backend.setLibrary("shared");
        QTRY_COMPARE(tiles(), QStringList{"ours-1 x2"});
        QTRY_COMPARE(backend.mediaKindCounts().value(6).toInt(), 1);
    }

    void peekAsksForAtMostFourFrames() {
        Stack s;
        QVERIFY(s.open());
        const auto rest = [&](int frame) {
            s.burst->peek(kTop, (frame + 0.5) / 10);
            s.answer();
        };
        rest(4);
        QCOMPARE(s.burst->peekIndex(), 4);
        QCOMPARE(s.asked, QStringList()); // the tile has the top photo's picture
        for (const int frame : {0, 1, 2, 3, 5, 0})
            rest(frame);
        QCOMPARE(s.asked, (QStringList{"b-0", "b-1", "b-2", "b-3"}));
        rest(5);
        QCOMPARE(s.asked.size(), 4);
        // Room for the one on show, whichever way a download ends; one that failed isn't asked for again.
        s.burst->frameLoaded("icloud|b-0", false);
        QCOMPARE(s.asked.mid(4), QStringList{"b-5"});
        s.burst->frameLoaded("icloud|b-5", true);
        QVERIFY(s.burst->peekUrl().contains("b-5"));
        rest(0);
        rest(5);
        QCOMPARE(s.asked.size(), 5);
        QVERIFY(s.burst->peekUrl().contains("b-5"));
        s.burst->frameLoaded("icloud|other", true);
        // What is on its way is given up with the tile, and nothing else.
        s.burst->endPeek();
        QCOMPARE(s.cancelled, (QStringList{"b-1", "b-2", "b-3"}));
        QCOMPARE(s.burst->peekUrl(), QString());
        s.answer();
        QCOMPARE(s.asked.size(), 5);
    }

    void peekDropsLateAnswers() {
        Stack s;
        QVERIFY(s.open());
        QSignalSpy changed(s.burst.get(), &chitra::BurstController::peekChanged);
        // Left before its frames were read.
        s.burst->peek(kTop, 0.1);
        s.burst->endPeek();
        QCOMPARE(changed.size(), 2);
        s.answer();
        QCOMPARE(changed.size(), 2);
        QCOMPARE(s.burst->peekIndex(), -1);
        // The latest place counts, and steps made meanwhile.
        s.burst->peek(kTop, 0.1);
        s.burst->peek(kTop, 0.95);
        s.answer();
        QCOMPARE(s.burst->peekIndex(), 9);
        s.burst->endPeek();
        for (int i = 0; i < 2; ++i)
            s.burst->stepPeek(kTop, 1);
        s.answer();
        QCOMPARE(s.burst->peekIndex(), 6);
        // Another number of frames in the catalog ends it; the same one doesn't.
        s.burst->catalogChanged({{kTop, 10}});
        QCOMPARE(s.burst->peekIndex(), 6);
        s.burst->catalogChanged({{kTop, 9}});
        QCOMPARE(s.burst->peekKey(), QString());
        // No stack any more.
        QVERIFY(s.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id != 'b-4';"));
        s.burst->peek(kTop, 0.1);
        s.answer();
        QCOMPARE(s.burst->peekKey(), QString());
    }

    void stackKeepsItsFramesWhileItIsOpen() {
        Stack s;
        QVERIFY(s.open());
        QSignalSpy frameChanged(s.burst.get(), &chitra::BurstController::frameChanged);
        s.burst->openStack(kTop, 10);
        QCOMPARE(s.burst->count(), 10); // what the viewer leaves room for
        QCOMPARE(s.burst->current(), -1);
        s.burst->step(1);
        s.answer();
        QCOMPARE(s.shown(), QString("b-5"));
        QCOMPARE(s.burst->lastStep(), 1);
        s.burst->step(-1);
        QCOMPARE(s.shown(), QString("top"));
        QCOMPARE(s.burst->lastStep(), -1);
        s.burst->show(8);
        QCOMPARE(s.shown(), QString("b-8"));
        QCOMPARE(s.burst->lastStep(), 0);

        // Frames that got their own tile stay; those deleted or hidden in iCloud go; none joins.
        QVERIFY(s.sql("UPDATE assets SET is_hidden = 0, is_favorite = 1 WHERE asset_id IN ('b-8', 'b-1');"
                      "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-0'; UPDATE assets SET is_hidden = 1 WHERE asset_id = 'b-9';"
                      "UPDATE assets SET burst_id = 'b', is_hidden = 2 WHERE asset_id = 'plain';"));
        frameChanged.clear();
        s.burst->catalogChanged({{kTop, 7}});
        s.answer();
        QCOMPARE(s.strip(), (QStringList{"b-1", "b-2", "b-3", "b-4", "b-5", "b-6", "b-7", "b-8"}));
        QCOMPARE(s.shown(), QString("b-8"));
        QVERIFY(s.burst->frameOnShow()->flags & chitra::FlagFavorite);
        QCOMPARE(frameChanged, (QList<QVariantList>{{false, false}})); // the same photo, with a heart
        s.burst->catalogChanged({{kTop, 7}});
        s.answer();
        QCOMPARE(frameChanged.size(), 1);

        // The last one goes: the one before it. One in the middle: the next.
        s.burst->framesDeleted({"icloud|b-8"});
        QCOMPARE(s.shown(), QString("b-7"));
        s.burst->show(1);
        s.burst->framesDeleted({"icloud|b-2", "icloud|b-1"});
        QCOMPARE(s.shown(), QString("b-3"));
        // All but the top photo: no stack.
        s.burst->framesDeleted({"icloud|b-3", "icloud|b-5", "icloud|b-6", "icloud|b-7"});
        QCOMPARE(s.shown(), QString("none"));
        QCOMPARE(s.strip(), QStringList());

        // Answers for a stack that was left.
        s.burst->openStack(kTop, 10);
        s.burst->openStack("icloud|plain", 0);
        QSignalSpy stackChanged(s.burst.get(), &chitra::BurstController::stackChanged);
        s.answer();
        QCOMPARE(s.shown(), QString("none"));
        QCOMPARE(stackChanged.size(), 0);
    }

    // One frame went and another came, which leaves the number as it was.
    void aFrameReplacedIsToldWithoutTheCount() {
        Stack s;
        QVERIFY(s.open());
        QSignalSpy frameChanged(s.burst.get(), &chitra::BurstController::frameChanged);
        const auto replace = [&](const char *gone, const char *come) {
            return s.sql(QByteArray("UPDATE assets SET is_deleted = (asset_id = '") + gone + "') WHERE asset_id IN ('" + gone + "', '" + come + "')");
        };
        QVERIFY(s.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-9'"));
        s.burst->peek(kTop, 0.1);
        s.answer();
        s.burst->catalogChanged({{kTop, 9}});
        s.answer();
        QCOMPARE(s.burst->peekKey(), kTop); // nothing changed
        QVERIFY(replace("b-3", "b-9"));
        s.burst->catalogChanged({{kTop, 9}});
        s.answer();
        QCOMPARE(s.burst->peekKey(), QString());

        // The one that went has a tile of its own now.
        s.burst->peek(kTop, 0.1);
        s.answer();
        QVERIFY(s.sql("UPDATE assets SET is_hidden = 0, is_favorite = 1 WHERE asset_id = 'b-9'; UPDATE assets SET is_deleted = 0 WHERE asset_id = 'b-3'"));
        s.burst->catalogChanged({{kTop, 9}});
        s.answer();
        QCOMPARE(s.burst->peekKey(), QString());
        QVERIFY(s.sql("UPDATE assets SET is_hidden = 2, is_favorite = 0 WHERE asset_id = 'b-9'; UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-3'"));

        s.burst->openStack(kTop, 9);
        s.answer();
        s.burst->show(s.strip().indexOf("b-2"));
        QVERIFY(s.sql("UPDATE assets SET capture_epoch_ms = capture_epoch_ms - 60000 WHERE asset_id = 'b-2'"));
        const qint64 taken = s.burst->frameOnShow()->captureEpochMs;
        frameChanged.clear();
        s.burst->catalogChanged({{kTop, 9}});
        s.answer();
        QCOMPARE(s.burst->frameOnShow()->captureEpochMs, taken - 60000);
        QCOMPARE(frameChanged, (QList<QVariantList>{{false, false}}));
        frameChanged.clear();
        QVERIFY(replace("b-2", "b-3"));
        s.burst->catalogChanged({{kTop, 9}});
        s.answer();
        QCOMPARE(s.strip(), (QStringList{"b-0", "b-1", "b-4", "b-5", "b-6", "b-7", "b-8", "b-9"}));
        QCOMPARE(frameChanged, (QList<QVariantList>{{true, false}})); // not by the user, so nothing is read ahead for it

        // Opened from a tile while that was being checked.
        s.burst->closeStack();
        s.burst->peek(kTop, 0.1);
        s.answer();
        QVERIFY(replace("b-6", "b-2"));
        s.burst->catalogChanged({{kTop, 9}});
        s.burst->openStack(kTop, 9);
        s.answer();
        QVERIFY(!s.strip().contains("b-6"));
    }

    // The frames were read, and the answer waits behind the news that one of them is gone.
    void aReadFromBeforeAChangeIsNotUsed() {
        Stack s;
        QVERIFY(s.open());
        s.burst->stepPeek(kTop, 1);
        s.pool.waitForDone();
        QVERIFY(s.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-5'"));
        s.burst->catalogChanged({{kTop, 9}});
        s.answer();
        QCOMPARE(s.burst->peekCount(), 9);
        QCOMPARE(s.burst->peekIndex(), 5); // the step is kept: to b-6
        s.burst->endPeek();

        s.burst->openStack(kTop, 9);
        s.burst->step(1);
        s.pool.waitForDone();
        QVERIFY(s.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-6'"));
        s.burst->catalogChanged({{kTop, 8}});
        s.answer();
        QCOMPARE(s.strip(), (QStringList{"b-0", "b-1", "b-2", "b-3", "b-4", "b-7", "b-8", "b-9"}));
        QCOMPARE(s.shown(), QString("b-7"));
    }

    void stepsBeforeTheReadGoFromThePointer() {
        Stack s;
        QVERIFY(s.open());
        s.burst->peek(kTop, 0.15);
        s.burst->stepPeek(kTop, 1);
        s.burst->stepPeek(kTop, 1);
        s.answer();
        QCOMPARE(s.burst->peekIndex(), 3);
        s.burst->endPeek();
        s.burst->peek(kTop, 0.15);
        s.burst->stepPeek(kTop, 1);
        s.burst->peek(kTop, 0.75);
        s.answer();
        QCOMPARE(s.burst->peekIndex(), 7);
    }

    void tellsThatTheTopPhotoIsGone() {
        Stack s;
        QVERIFY(s.open());
        QSignalSpy gone(s.burst.get(), &chitra::BurstController::topGone);
        s.burst->openStack(kTop, 10);
        s.answer();
        QVERIFY(s.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-3'"));
        s.burst->catalogChanged({{kTop, 9}});
        s.answer();
        QCOMPARE(gone.size(), 0);
        QVERIFY(s.sql("UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-4'"));
        s.burst->catalogChanged({});
        s.answer();
        QCOMPARE(gone.size(), 1);
    }

    void stackOpensOnTheFrameATileShows() {
        Stack s;
        QVERIFY(s.open());
        s.burst->peek(kTop, 0.25);
        s.answer();
        s.burst->openStack(kTop, 10);
        QCOMPARE(s.shown(), QString("b-2")); // at once
        QCOMPARE(s.burst->peekKey(), QString());
        s.burst->peek(kTop, 0.25);
        s.answer();
        s.burst->openStack("icloud|plain", 0);
        QCOMPARE(s.shown(), QString("none"));
    }

    void listsWhatADeletionTakes() {
        Stack s;
        QVERIFY(s.open());
        QList<QStringList> lists;
        const auto done = [&](const QStringList &ids, const QStringList &folded) { lists << ids << folded; };
        s.burst->list({"plain", "b-4"}, {kTop}, done);
        QVERIFY(s.burst->listing());
        QCOMPARE(lists.size(), 0);
        s.answer();
        const QStringList folded{"b-0", "b-1", "b-2", "b-3", "b-5", "b-6", "b-7", "b-8", "b-9"};
        QVERIFY(!s.burst->listing());
        QCOMPARE(lists.value(0), QStringList({"plain", "b-4"}) + folded);
        QCOMPARE(lists.value(1), folded);
        // Another library meanwhile.
        s.burst->list({"b-4"}, {kTop}, done);
        s.burst->reset();
        QVERIFY(!s.burst->listing());
        s.answer();
        QCOMPARE(lists.size(), 2);
        // In Bursts a favorite goes with the rest, and isn't among those that go if the top photo is kept.
        s.whole = true;
        QVERIFY(s.sql("UPDATE assets SET is_favorite = 1, is_hidden = 0 WHERE asset_id = 'b-9'"));
        s.burst->list({"b-4"}, {kTop}, done);
        s.answer();
        QCOMPARE(lists.value(2), QStringList{"b-4"} + folded);
        QCOMPARE(lists.value(3), folded.mid(0, 8));
    }
};

CHITRA_TEST_CLASS(BurstTests)

#include "chitra_tests_bursts.moc"
