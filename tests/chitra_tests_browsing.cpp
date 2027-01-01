// Core tests: browsing. Run with `chitra_tests BrowsingTests [testFunction...]`.
#include "chitra_test_support.h"
#include "infopanel.h"
#include "mapcontroller.h"
#include "maptileprovider.h"
#include "photocorners.h"
#include "translator.h"

class BrowsingTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    void exifReaderReadsCameraAndExposureInBothByteOrders() {
        for (const bool le : {true, false}) {
            const chitra::ExifInfo e = chitra::ExifReader::parseJpeg(jpegWithApp1(tinyJpeg(), iphoneExifTiff(le)));
            QCOMPARE(e.cameraName(), QString("Apple iPhone 16 Pro"));
            QCOMPARE(e.lensName(), QString("Back triple camera 6.765mm f/1.78"));
            QCOMPARE(e.apertureText(), QString("ƒ1.78"));
            QCOMPARE(e.shutterText(), QString("1/120 s"));
            QCOMPARE(e.isoText(), QString("ISO 80"));
            QCOMPARE(e.focalText(), QString("24 mm"));
            QCOMPARE(e.exposureBiasText(), QString("−0.3 ev"));
        }
        // A camera whose model doesn't repeat the maker, a long exposure, no bias.
        TiffWriter w{true};
        const chitra::ExifInfo fuji = chitra::ExifReader::parseJpeg(jpegWithApp1(tinyJpeg(),
            w.build({w.ascii(0x010F, "FUJIFILM"), w.ascii(0x0110, "X100V")},
                    {w.rational(0x829A, 2, 1), w.rational(0x920A, 23, 1)})));
        QCOMPARE(fuji.cameraName(), QString("FUJIFILM X100V"));
        QCOMPARE(fuji.shutterText(), QString("2 s"));
        QCOMPARE(fuji.focalText(), QString("23 mm"));
        QVERIFY(fuji.exposureBiasText().isEmpty());
        QVERIFY(fuji.apertureText().isEmpty());
        // An iPhone model already names its maker in some exports ("Apple iPhone 8").
        const chitra::ExifInfo apple = chitra::ExifReader::parseJpeg(jpegWithApp1(tinyJpeg(),
            w.build({w.ascii(0x010F, "Apple"), w.ascii(0x0110, "Apple iPhone 8")}, {})));
        QCOMPARE(apple.cameraName(), QString("Apple iPhone 8"));
    }

    void exifReaderSurvivesCorruptAndMissingData() {
        const QByteArray good = jpegWithApp1(tinyJpeg(), iphoneExifTiff(true));
        QVERIFY(chitra::ExifReader::parseJpeg(tinyJpeg()).isEmpty());               // no APP1
        QVERIFY(chitra::ExifReader::parseJpeg(QByteArray("not a jpeg")).isEmpty());
        QVERIFY(chitra::ExifReader::parseJpeg(QByteArray()).isEmpty());
        QVERIFY(chitra::ExifReader::readFile(QString()).isEmpty());
        QVERIFY(chitra::ExifReader::readFile("/nonexistent/thumb.jpg").isEmpty());
        // Every truncation, and garbage over the TIFF block, must neither crash nor read out of bounds.
        for (int n = 0; n < 220 && n < good.size(); ++n)
            chitra::ExifReader::parseJpeg(good.left(n));
        for (int at = 12; at < 200; at += 3) {
            QByteArray bad = good;
            for (int k = 0; k < 4 && at + k < bad.size(); ++k)
                bad[at + k] = char(0xff);
            chitra::ExifReader::parseJpeg(bad);
        }
    }

    void infoPanelDescribesViewerPhotosWithoutWaitingOnSteps() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("info", QDate(2025, 3, 15), 1, 4);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const QByteArray a0 = rows[0].id.toUtf8(), a1 = rows[1].id.toUtf8(), a2 = rows[2].id.toUtf8();
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET latitude = 38.7139, longitude = -9.1334 WHERE asset_id = '" + a0 + "';"
            "UPDATE assets SET latitude = 0, longitude = 0, zone_name = 'SharedSync-1' WHERE asset_id = '" + a1 + "';"
            "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'al1', 'album', 'Lisbon 2025'),"
            " ('icloud', 'al2', 'folder', 'Trips'), ('icloud', 'al3', 'album', 'Gone');"
            "UPDATE albums SET is_deleted = 1 WHERE album_id = 'al3';"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'al1', '" + a0 + "'),"
            " ('icloud', 'al2', '" + a0 + "'), ('icloud', 'al3', '" + a0 + "');"));
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, opts.cacheDir);
            // Photo 0 and 2 have Apple's EXIF in the thumbnail; photo 1 has a plain JPEG.
            QVERIFY(!cache.storeBytes("t-" + rows[0].id, chitra::CacheTier::Thumb, "jpg",
                                      jpegWithApp1(tinyJpeg(), iphoneExifTiff(true))).isEmpty());
            QVERIFY(!cache.storeBytes("t-" + rows[1].id, chitra::CacheTier::Thumb, "jpg", tinyJpeg()).isEmpty());
            QVERIFY(!cache.storeBytes("t-" + rows[2].id, chitra::CacheTier::Thumb, "jpg",
                                      jpegWithApp1(tinyJpeg(), iphoneExifTiff(false))).isEmpty());
        }

        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        std::unique_ptr<chitra::MapTileProvider> tiles(backend.createMapTileProvider());
        auto detach = qScopeGuard([&backend] { backend.detachMapTileProvider(); });
        QTRY_COMPARE(backend.totalCount(), 4);
        chitra::InfoPanel *info = backend.info();
        QVERIFY(!info->isOpen());
        // Grid with the drawer closed: nothing to describe, nothing read.
        backend.setFocusedIndex(0);
        QVERIFY(info->details().isEmpty());

        // The viewer header needs when and where even with the drawer closed.
        backend.openViewer(0);
        QVariantMap d = info->details();
        QCOMPARE(d.value("key").toString(), "icloud|" + rows[0].id);
        QCOMPARE(d.value("filename").toString(), rows[0].id + ".HEIC");
        QCOMPARE(d.value("formatText").toString(), QString("HEIC"));
        QVERIFY(!d.value("dateText").toString().isEmpty());
        QCOMPARE(d.value("offsetText").toString(), QString("GMT"));
        QCOMPARE(d.value("library").toString(), QString("personal"));
        QTRY_VERIFY(info->details().value("ready").toBool());
        d = info->details();
        QCOMPARE(d.value("place").toString(), QString("Lisbon"));
        QCOMPARE(d.value("gpsText").toString(), QString("38.7139° N, 9.1334° W"));
        QVERIFY(!d.contains("albums") && !d.contains("camera")); // for the drawer
        info->setOpen(true);
        QVERIFY(!info->details().value("ready").toBool());
        QTRY_VERIFY(info->details().value("ready").toBool());
        d = info->details();
        QCOMPARE(d.value("place").toString(), QString("Lisbon"));
        QCOMPARE(d.value("albums").toList().size(), 1); // not the folder, not the deleted album
        QCOMPARE(d.value("albums").toList().first().toMap().value("name").toString(), QString("Lisbon 2025"));
        QCOMPARE(d.value("camera").toString(), QString("Apple iPhone 16 Pro"));
        QCOMPARE(d.value("shutter").toString(), QString("1/120 s"));

        // Stepping lands on read-ahead details in the same call: no frame without them.
        QTRY_VERIFY(info->isCached("icloud|" + rows[1].id));
        backend.stepViewer(1);
        d = info->details();
        QCOMPARE(d.value("key").toString(), "icloud|" + rows[1].id);
        QVERIFY(d.value("ready").toBool());
        QCOMPARE(d.value("library").toString(), QString("shared"));
        QVERIFY(!d.contains("latitude")); // 0,0 is "no location", not the Gulf of Guinea
        QVERIFY(!d.contains("place"));
        QVERIFY(!d.contains("camera")); // a thumbnail without EXIF hides the section
        QTRY_VERIFY(info->isCached("icloud|" + rows[2].id));
        backend.stepViewer(1);
        QCOMPARE(info->details().value("iso").toString(), QString("ISO 80")); // big-endian EXIF

        // Photo 3's thumbnail isn't on disk yet: no camera, until it arrives.
        QTRY_VERIFY(info->isCached("icloud|" + rows[3].id));
        backend.stepViewer(1);
        QVERIFY(info->details().value("ready").toBool());
        QVERIFY(!info->details().contains("camera"));
        QVERIFY(!backend.cacheManager()->storeBytes("t-" + rows[3].id, chitra::CacheTier::Thumb, "jpg",
                                                    jpegWithApp1(tinyJpeg(), iphoneExifTiff(true))).isEmpty());
        emit backend.assetThumbReady("icloud|" + rows[3].id);
        QTRY_COMPARE(info->details().value("camera").toString(), QString("Apple iPhone 16 Pro"));

        // Closing the viewer with the drawer closed stops describing anything.
        info->setOpen(false);
        backend.closeViewer();
        QVERIFY(info->details().isEmpty());
    }

    void infoPanelFollowsGridFocusAndSummarisesSelection() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVector<SyncRow> rows = syncRows("sel", QDate(2025, 3, 16), 2, 3);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 38.7139, longitude = -9.1334;"
                                "UPDATE masters SET item_type = 'video' WHERE master_id = 'm-" + rows[1].id.toUtf8() + "';"));

        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        std::unique_ptr<chitra::MapTileProvider> tiles(backend.createMapTileProvider());
        auto detach = qScopeGuard([&backend] { backend.detachMapTileProvider(); });
        QTRY_COMPARE(backend.totalCount(), 6);
        chitra::InfoPanel *info = backend.info();

        backend.setFocusedIndex(2);
        QVERIFY(info->details().isEmpty());
        info->toggle();
        QVERIFY(info->isOpen());
        QCOMPARE(info->details().value("key").toString(), "icloud|" + rows[2].id);
        backend.moveFocus(1);
        QCOMPARE(info->details().value("key").toString(), "icloud|" + rows[3].id);

        // Three selected (one video) across both days.
        backend.toggleSelected(0);
        backend.toggleSelected(1);
        backend.toggleSelected(4);
        QTRY_VERIFY(info->details().value("multi").toBool());
        QTRY_VERIFY(info->details().value("ready").toBool());
        const QVariantMap d = info->details();
        QCOMPARE(d.value("count").toInt(), 3);
        QCOMPARE(d.value("photos").toInt(), 2);
        QCOMPARE(d.value("videos").toInt(), 1);
        QVERIFY(d.value("dateRange").toString().contains(QStringLiteral(" – ")));
        QCOMPARE(d.value("places").toString(), QString("Lisbon"));

        backend.clearSelection();
        QTRY_VERIFY(!info->details().value("multi").toBool());
        QCOMPARE(info->details().value("key").toString(), "icloud|" + rows[3].id);

        // Select All (Ctrl+A) is summarised like any selection, and so is one photo taken out of it.
        backend.selectAll();
        QTRY_COMPARE(info->details().value("count").toInt(), 6);
        QTRY_VERIFY(info->details().value("ready").toBool());
        QCOMPARE(info->details().value("videos").toInt(), 1);
        QCOMPARE(info->details().value("places").toString(), QString("Lisbon"));
        backend.toggleSelected(1);
        QTRY_COMPARE(info->details().value("count").toInt(), 5);
        QCOMPARE(info->details().value("videos").toInt(), 0);
        backend.clearSelection();
        QTRY_VERIFY(!info->details().value("multi").toBool());

        // Places has no drawer.
        backend.openMap();
        QVERIFY(info->details().isEmpty());
    }

    // Ctrl+A selects the whole view without a key per photo: deselecting, re-selecting a
    // range and clearing work against it, and nothing is selected outside the view.
    void selectAllCoversTheViewAndTakesPhotosOut() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("all", QDate(2025, 3, 16), 4, 5);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 20);
        QSignalSpy changed(&backend, &chitra::Backend::selectionChanged);

        backend.selectAll();
        QCOMPARE(changed.count(), 1);
        QCOMPARE(backend.selectedCount(), 20);
        for (int i = 0; i < 20; ++i)
            QVERIFY(backend.isSelected(i));
        QVERIFY(!backend.isSelected(20));
        backend.selectAll(); // already everything: no change to announce
        QCOMPARE(changed.count(), 1);

        backend.setFocusedIndex(7);
        backend.toggleSelected(7);
        QCOMPARE(backend.selectedCount(), 19);
        QVERIFY(!backend.isSelected(7));
        QVERIFY(backend.isSelected(6) && backend.isSelected(8));
        backend.toggleSelected(9);
        QCOMPARE(backend.selectedCount(), 18);
        backend.selectRangeTo(6); // from 9, the last one clicked: 7 and 9 come back
        QCOMPARE(backend.selectedCount(), 20);
        QVERIFY(backend.isSelected(7) && backend.isSelected(9));

        // Export of the selection asks for a folder, as for any batch.
        backend.toggleSelected(0);
        backend.exportCurrentOrSelected();
        QCOMPARE(picker.directoryRequests, 1);

        backend.clearSelection();
        QCOMPARE(backend.selectedCount(), 0);
        for (int i = 0; i < 20; ++i)
            QVERIFY(!backend.isSelected(i));
        backend.selectAll();
        backend.setView("favorites"); // another view starts with nothing selected
        QCOMPARE(backend.selectedCount(), 0);
    }

    // Select Day (#496) takes a whole day in or out in one change and touches no other day.
    // Info is about the selection. With one photo selected that is the photo it describes, even
    // when the focus is on another: Select Day on a day of one photo leaves the focus alone.
    void infoDescribesTheOneSelectedPhoto() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVector<SyncRow> rows = syncRows("d", QDate(2025, 5, 10), 2, 3);
        rows.push_back(syncRows("single", QDate(2024, 1, 2), 1, 1).first());
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 7);
        auto *info = backend.info();
        info->setOpen(true);
        backend.setFocusedIndex(0);
        const QString focused = backend.rowModel()->compositeKeyAt(0);
        const QString single = backend.rowModel()->compositeKeyAt(6);
        QCOMPARE(backend.rowModel()->localDayAt(6), 20240102);
        QTRY_COMPARE(info->details().value("key").toString(), focused);

        backend.toggleDaySelected(20240102);
        QCOMPARE(backend.selectedCount(), 1);
        QCOMPARE(backend.focusedIndex(), 0);
        QTRY_COMPARE(info->details().value("key").toString(), single);

        // Nothing selected: the focused photo again.
        backend.clearSelection();
        QTRY_COMPARE(info->details().value("key").toString(), focused);

        // The same one photo, left over from Select All: the keys then name the photos taken out.
        backend.selectAll();
        backend.toggleDaySelected(20250510);
        backend.toggleDaySelected(20250509);
        QCOMPARE(backend.selectedCount(), 1);
        QVERIFY(backend.isSelected(6));
        QCOMPARE(backend.focusedIndex(), 0);
        QTRY_COMPARE(info->details().value("key").toString(), single);
        // Moving the focus among the photos taken out changes nothing.
        backend.setFocusedIndex(2);
        QTest::qWait(50);
        QCOMPARE(info->details().value("key").toString(), single);
    }

    void toggleDaySelectsOneWholeDay() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        // 70 days over three months, newest first; then a day of one photo, and undated ones.
        QVector<SyncRow> rows = syncRows("d", QDate(2025, 5, 10), 70, 3);
        SyncRow single = syncRows("single", QDate(2024, 1, 2), 1, 1).first();
        single.favorite = true;
        rows.push_back(single);
        for (SyncRow undated : syncRows("undated", QDate(2023, 1, 1), 1, 2)) {
            undated.localDay = 0;
            undated.captureMs = 0;
            rows.push_back(undated);
        }
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        const int total = 70 * 3 + 1 + 2;
        QTRY_COMPARE(backend.rowModel()->loadedCount(), total);
        QSignalSpy changed(&backend, &chitra::Backend::selectionChanged);
        // The selected photos, by the day the fixture gave them.
        const auto selectedKeys = [&] {
            QStringList keys;
            for (int i = 0; i < backend.rowModel()->loadedCount(); ++i)
                if (backend.isSelected(i))
                    keys << backend.rowModel()->compositeKeyAt(i);
            keys.sort();
            return keys;
        };
        const auto keysOf = [&](const QList<int> &days) {
            QStringList keys;
            for (const SyncRow &r : rows)
                if (days.contains(r.localDay))
                    keys << "icloud|" + r.id;
            keys.sort();
            return keys;
        };

        const int middle = 20250410, first = 20250510, last = 20240102;
        int changes = 0;
        for (const int day : {middle, first, last}) {
            QVERIFY(!backend.isDaySelected(day));
            backend.toggleDaySelected(day);
            QCOMPARE(changed.count(), ++changes);
            QCOMPARE(selectedKeys(), keysOf({day}));
            QCOMPARE(backend.selectedCount(), day == last ? 1 : 3);
            QVERIFY(backend.isDaySelected(day));
            backend.toggleDaySelected(day);
            QCOMPARE(changed.count(), ++changes);
            QCOMPARE(backend.selectedCount(), 0);
        }

        // Part of the day selected, and a photo of another day: the rest of the day joins them,
        // and deselecting the day leaves the other one.
        const int other = backend.rowModel()->indexInDay(20250509, 1);
        const int part = backend.rowModel()->indexInDay(middle, 1);
        const QString otherKey = backend.rowModel()->compositeKeyAt(other);
        backend.toggleSelected(other);
        backend.toggleSelected(part);
        QVERIFY(!backend.isDaySelected(middle));
        backend.toggleDaySelected(middle);
        QCOMPARE(backend.selectedCount(), 4);
        QVERIFY(backend.isDaySelected(middle) && backend.isSelected(other));
        backend.toggleDaySelected(middle);
        QCOMPARE(selectedKeys(), QStringList{otherKey});
        backend.clearSelection();

        // Against Select All, where the photos taken out are what is stored.
        backend.selectAll();
        QVERIFY(backend.isDaySelected(middle));
        backend.toggleDaySelected(middle);
        QCOMPARE(backend.selectedCount(), total - 3);
        QVERIFY(!backend.isDaySelected(middle) && backend.isDaySelected(first));
        backend.toggleSelected(part);
        QVERIFY(!backend.isDaySelected(middle));
        backend.toggleDaySelected(middle);
        QCOMPARE(backend.selectedCount(), total);
        backend.clearSelection();

        // Undated photos are no day, and neither is a day the view doesn't have.
        changed.clear();
        backend.toggleDaySelected(0);
        backend.toggleDaySelected(20200101);
        QVERIFY(!backend.isDaySelected(0));
        QCOMPARE(changed.count(), 0);
        QCOMPARE(backend.selectedCount(), 0);
        backend.setView("favorites");
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 1);
        changed.clear();
        backend.toggleDaySelected(middle); // a heading of the view before
        QCOMPARE(changed.count(), 0);
        QCOMPARE(backend.selectedCount(), 0);
        backend.toggleDaySelected(last);
        QCOMPARE(selectedKeys(), keysOf({last}));
    }

    // Select All during a startup load counts, exports and drags the photos loaded so far, and
    // the rest join as they stream in. Taking every photo out again leaves no selection behind
    // to catch the photos that load later. The rest of each load is held back until the test
    // lets it go, so what has loaded doesn't depend on thread timing.
    void selectAllFollowsAStreamedLoad() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"),
                                  syncRows("s", QDate(2026, 11, 30), 100, 25))); // 2,500 photos
        const int first = chitra::CatalogLoader::kFirstPartRows;
        {
            QSemaphore rest;
            opts.afterLoaderFirstPart = [&rest] { rest.acquire(); };
            FakeFilePicker picker;
            chitra::Backend backend(opts, &picker);
            const auto release = qScopeGuard([&rest] { rest.release(100); });
            QCOMPARE(backend.totalCount(), 2500);
            QCOMPARE(backend.rowModel()->loadedCount(), first);
            backend.selectAll();
            QCOMPARE(backend.selectedCount(), first);
            QSignalSpy changed(&backend, &chitra::Backend::selectionChanged);
            rest.release();
            QTRY_COMPARE(backend.rowModel()->loadedCount(), 2500);
            QVERIFY(changed.count() > 0); // tiles and the Info summary hear about the new photos
            QCOMPARE(backend.selectedCount(), 2500);
            QVERIFY(backend.isSelected(2499));
        }
        {
            QSemaphore rest;
            opts.afterLoaderFirstPart = [&rest] { rest.acquire(); };
            FakeFilePicker picker;
            chitra::Backend backend(opts, &picker);
            const auto release = qScopeGuard([&rest] { rest.release(100); });
            QCOMPARE(backend.rowModel()->loadedCount(), first);
            backend.selectAll();
            for (int i = 0; i < first; ++i)
                backend.toggleSelected(i);
            QCOMPARE(backend.selectedCount(), 0);
            rest.release();
            QTRY_COMPARE(backend.rowModel()->loadedCount(), 2500);
            QCOMPARE(backend.selectedCount(), 0);
            QVERIFY(!backend.isSelected(2499));
        }
    }

    // A Select All whose photos are all gone (one taken out, the other deleted on the phone)
    // is no selection: a photo that syncs in afterwards stays unselected.
    void emptiedSelectAllLeavesLaterPhotosUnselected() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        const QVector<SyncRow> seed = syncRows("r", QDate(2026, 11, 30), 1, 2);
        QVERIFY(seedICloudCatalog(dbPath, seed));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        QVERIFY(!opts.syncExecutable.isEmpty());
        opts.autoStartICloud = true;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_COMPARE(backend.syncPhase(), QString("idle"));
        chitra::PhotoRowModel *model = backend.rowModel();

        backend.selectAll();
        backend.toggleSelected(model->indexForKey("icloud|" + seed.at(0).id));
        QCOMPARE(backend.selectedCount(), 1);
        SyncRow gone = seed.at(1);
        gone.deleted = true;
        QVERIFY(write(dir.filePath("batch-1.sql"), syncUpsertSql({gone})));
        QSignalSpy changed(&backend, &chitra::Backend::selectionChanged);
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 1);
        QCOMPARE(backend.selectedCount(), 0);
        QVERIFY(changed.count() > 0); // the "1 selected" label hears that it is gone

        const QVector<SyncRow> arrived = syncRows("new", QDate(2026, 12, 8), 1, 1);
        QVERIFY(write(dir.filePath("batch-2.sql"), syncUpsertSql(arrived)));
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 2);
        QTRY_COMPARE(backend.syncPhase(), QString("idle"));
        QCOMPARE(backend.selectedCount(), 0);
        QVERIFY(!backend.isSelected(model->indexForKey("icloud|" + arrived.at(0).id)));
    }

    // [ and ] and the timeline rail focus a month's first photo, also in All, where a row can
    // start in the month before; the step from a photo finds the month above or below it.
    void monthJumpsFocusTheMonthsFirstPhoto() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        // Jan 2 and 1 2025 (0-5), Dec 31 and 30 2024 (6-11), 3 photos a day.
        const QVector<SyncRow> rows = syncRows("m", QDate(2025, 1, 2), 4, 3);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 12);
        chitra::PhotoRowModel *model = backend.rowModel();

        QCOMPARE(model->adjacentYearMonth(0, 1), 202412);
        QCOMPARE(model->adjacentYearMonth(5, 1), 202412);
        QCOMPARE(model->adjacentYearMonth(6, -1), 202501);
        QCOMPARE(model->adjacentYearMonth(11, -1), 202501);
        QCOMPARE(model->adjacentYearMonth(0, -1), -1);
        QCOMPARE(model->adjacentYearMonth(11, 1), -1);
        QCOMPARE(model->adjacentYearMonth(12, 1), -1);

        model->setColumns(5);
        for (const char *granularity : {"days", "all"}) {
            backend.setGridGranularity(QString::fromLatin1(granularity));
            backend.setFocusedIndex(0);
            QVERIFY(backend.jumpToYearMonth(2024, 12) >= 0);
            QCOMPARE(backend.focusedIndex(), 6); // All's second row starts at 5, still January
            QCOMPARE(model->compositeKeyAt(backend.focusedIndex()), "icloud|" + rows[6].id);
            backend.setFocusedIndex(11);
            QVERIFY(backend.jumpToYearMonth(2025, 1) >= 0);
            QCOMPARE(backend.focusedIndex(), 0);
            QVERIFY(backend.jumpToYear(2024) >= 0);
            QCOMPARE(backend.focusedIndex(), 6);
        }
    }

    void infoPanelTapTogglesHoldPeeksAndRemembersTheDrawer() {
        QTemporaryDir dir;
        QThreadPool pool;
        {
            chitra::SettingsStore settings(dir.filePath("settings.ini"), &pool);
            chitra::InfoPanel info({}, {}, &settings);
            QVERIFY(!info.isOpen());
            info.setPeekHoldMs(60 * 60 * 1000); // every release is a tap
            info.keyPressed();
            QVERIFY(info.isOpen()); // opens on the way down, so a peek shows at once
            info.keyReleased();
            QVERIFY(info.isOpen()); // tap: stays open
            info.keyPressed();
            info.keyReleased();
            QVERIFY(!info.isOpen()); // tap again: closed

            info.setPeekHoldMs(0); // every release is a hold
            info.keyPressed();
            QVERIFY(info.isOpen());
            info.keyReleased();
            QVERIFY(!info.isOpen()); // peek from closed: back to closed
            info.toggle();
            QVERIFY(info.isOpen());
            info.keyPressed();
            info.keyReleased();
            QVERIFY(info.isOpen()); // a hold while open leaves it open
            info.keyReleased();     // a stray release (no press seen) changes nothing
            QVERIFY(info.isOpen());
        }
        chitra::SettingsStore settings(dir.filePath("settings.ini"), &pool);
        chitra::InfoPanel again({}, {}, &settings);
        QVERIFY(again.isOpen()); // remembered across launches
    }

    // #461: the dates in Places are the day each photo was taken on where it was taken, whatever
    // this machine's zone. The first and third are a day ahead of UTC there, the others a day
    // behind, and the last two are in another month than in UTC.
    void placesDatesKeepTheCaptureDay() {
        struct Shot { QDateTime utc; int offsetSec; QDate local; double lat; double lon; };
        auto at = [](int day, int h, int m) { return QDateTime(QDate(2025, 3, day), QTime(h, m), QTimeZone::UTC); };
        const QVector<Shot> shots{
            {at(14, 20, 30), 9 * 3600, QDate(2025, 3, 15), 35.68, 139.69},
            {at(12, 2, 0), -8 * 3600, QDate(2025, 3, 11), 34.05, -118.24},
            {at(31, 20, 30), 9 * 3600, QDate(2025, 4, 1), -33.87, 151.21},
            {at(1, 2, 0), -8 * 3600, QDate(2025, 2, 28), 47.61, -122.33},
        };

        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("geo", QDate(2025, 3, 31), 1, shots.size());
        QVERIFY(seedICloudCatalog(dbPath, rows));
        for (int i = 0; i < shots.size(); ++i) {
            QVERIFY(execSql(dbPath, QStringLiteral("UPDATE assets SET capture_epoch_ms = %1, tz_offset_sec = %2, "
                                                   "local_day = %3, latitude = %4, longitude = %5 WHERE asset_id = '%6';")
                                        .arg(shots[i].utc.toMSecsSinceEpoch())
                                        .arg(shots[i].offsetSec)
                                        .arg(dayNumber(shots[i].local))
                                        .arg(shots[i].lat)
                                        .arg(shots[i].lon)
                                        .arg(rows[i].id)
                                        .toUtf8()));
        }
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QHash<QString, int> days;
            for (const chitra::GeoAsset &g : db.loadGeoAssets(chitra::Library::Both))
                days.insert(g.assetId, g.localDay);
            QCOMPARE(days.size(), int(shots.size()));
            for (int i = 0; i < shots.size(); ++i)
                QCOMPARE(days.value(rows[i].id), dayNumber(shots[i].local));
        }

        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        std::unique_ptr<chitra::MapTileProvider> tiles(backend.createMapTileProvider());
        auto detach = qScopeGuard([&backend] { backend.detachMapTileProvider(); });
        QTRY_COMPARE(backend.totalCount(), int(shots.size()));
        backend.openMap();
        chitra::MapController *map = backend.mapController();
        QTRY_COMPARE(map->totalGeoCount(), int(shots.size()));
        const QLocale loc;

        map->openVisiblePhotosDrawer();
        QHash<QString, QString> dates;
        for (const QVariant &v : map->drawerPhotos())
            dates.insert(v.toMap().value("compositeKey").toString(), v.toMap().value("dateText").toString());
        QCOMPARE(dates.size(), int(shots.size()));
        for (int i = 0; i < shots.size(); ++i)
            QCOMPARE(dates.value("icloud|" + rows[i].id), loc.toString(shots[i].local, QLocale::ShortFormat));
        QCOMPARE(map->drawerSubtitle(),
                 Translator::formatYearMonthRange(loc, shots[3].local, shots[2].local, false));

        // The third alone was taken in April there, though it was still March in UTC.
        map->setCenterAndZoom(shots[2].lat, shots[2].lon, 9.0);
        map->openVisiblePhotosDrawer();
        QCOMPARE(map->drawerPhotos().size(), 1);
        QCOMPARE(map->drawerSubtitle(),
                 Translator::formatYearMonthRange(loc, shots[2].local, shots[2].local, false));
    }

    // #455: a photo opened from the grid shows the wall clock where it was taken, the same as
    // `chitra show`, never UTC or this machine's zone.
    void gridPhotosKeepTheirCaptureTimeZone() {
        chitra::LightAsset there;
        there.tzOffsetSec = -(9 * 3600 + 1800);
        chitra::GridPhotos packed;
        packed.add(there);
        QCOMPARE(packed.photo(0).toLightAsset().tzOffsetSec, there.tzOffsetSec);
        there.tzOffsetSec = 0; // a zone corrected in iCloud alone must still refresh the grid
        packed.add(there);
        QVERIFY(packed.photo(0) != packed.photo(1));

        struct Shot { int offsetSec; QDateTime utc; QDateTime local; QString offset; };
        auto at = [](int day, int h, int m) { return QDateTime(QDate(2025, 3, day), QTime(h, m), QTimeZone::UTC); };
        const QVector<Shot> shots{
            {9 * 3600, at(20, 1, 15), at(20, 10, 15), "GMT+9"},
            {-8 * 3600, at(18, 20, 40), at(18, 12, 40), QString::fromUtf8("GMT\u22128")},
            {5 * 3600 + 1800, at(16, 6, 0), at(16, 11, 30), "GMT+5:30"},
            {9 * 3600, at(14, 20, 30), at(15, 5, 30), "GMT+9"},                          // next day here
            {-8 * 3600, at(12, 2, 0), at(11, 18, 0), QString::fromUtf8("GMT\u22128")},   // previous day
            {-8 * 3600, QDateTime(QDate(1958, 7, 4), QTime(2, 30), QTimeZone::UTC), QDateTime(QDate(1958, 7, 3), QTime(18, 30), QTimeZone::UTC),
             QString::fromUtf8("GMT\u22128")}, // #628: before 1970
        };

        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("tz", QDate(2025, 3, 20), 1, shots.size());
        QVERIFY(seedICloudCatalog(dbPath, rows));
        for (int i = 0; i < shots.size(); ++i) {
            const int localDay = dayNumber(shots[i].local.date());
            QVERIFY(execSql(dbPath, QStringLiteral("UPDATE assets SET capture_epoch_ms = %1, tz_offset_sec = %2, "
                                                   "local_day = %3 WHERE asset_id = '%4';")
                                        .arg(shots[i].utc.toMSecsSinceEpoch())
                                        .arg(shots[i].offsetSec)
                                        .arg(localDay)
                                        .arg(rows[i].id)
                                        .toUtf8()));
        }

        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), int(shots.size()));
        chitra::InfoPanel *info = backend.info();
        info->toggle();
        const QLocale loc;
        auto text = [&] {
            const QVariantMap d = info->details();
            return QStringList{d.value("dateText").toString(), d.value("timeText").toString(),
                               d.value("offsetText").toString(),
                               backend.viewerAsset().value("dateText").toString()};
        };
        for (int i = 0; i < shots.size(); ++i) {
            const Shot &shot = shots[i];
            const QString key = "icloud|" + rows[i].id;
            const int index = backend.rowModel()->indexForKey(key);
            QVERIFY(index >= 0);
            const QStringList expected{loc.toString(shot.local.date(), QLocale::LongFormat),
                                       loc.toString(shot.local.time(), QLocale::ShortFormat), shot.offset};
            const QString shortText = loc.toString(shot.local, QLocale::ShortFormat);

            // The drawer beside the grid, then the viewer opened from it.
            backend.setFocusedIndex(index);
            QCOMPARE(info->details().value("key").toString(), key);
            QCOMPARE(text().mid(0, 3), expected);
            QCOMPARE(backend.rowModel()->assetAt(index).value("dateText").toString(), shortText);
            backend.openViewer(index);
            QCOMPARE(info->details().value("key").toString(), key);
            const QStringList fromGrid = text();
            QCOMPARE(fromGrid, expected + QStringList{shortText});
            backend.closeViewer();

            // `chitra show` reads the photo from the catalog instead of the grid.
            backend.openUris({chitra::showUri(key)});
            QVERIFY(backend.viewerOpen());
            QCOMPARE(info->details().value("key").toString(), key);
            QCOMPARE(text(), fromGrid);
            backend.closeViewer();
        }

        // A summary of several photos spans the days they were taken on, not this machine's.
        backend.selectAll();
        QTRY_COMPARE(info->details().value("dateRange").toString(),
                     QString::fromUtf8("%1 \u2013 %2").arg(loc.toString(shots.last().local.date(), QLocale::ShortFormat),
                                                            loc.toString(shots.first().local.date(), QLocale::ShortFormat)));
        backend.clearSelection();

        // An album has its own query into the grid.
        QByteArray album = "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'al', 'album', 'A');";
        album += "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'al', '"
            + rows[3].id.toUtf8() + "');";
        QVERIFY(execSql(dbPath, album));
        backend.openAlbum("icloud", "al");
        QTRY_COMPARE(backend.totalCount(), 1);
        backend.openViewer(0);
        QCOMPARE(text().mid(1, 2), (QStringList{loc.toString(QTime(5, 30), QLocale::ShortFormat), "GMT+9"}));
    }

    void infoPanelFormatsCoordinatesAndOffsets() {
        QCOMPARE(chitra::InfoPanel::gpsText(-33.8568, 151.2153), QString("33.8568° S, 151.2153° E"));
        QCOMPARE(chitra::InfoPanel::offsetText(3600), QString("GMT+1"));
        QCOMPARE(chitra::InfoPanel::offsetText(19800), QString("GMT+5:30"));
        QCOMPARE(chitra::InfoPanel::offsetText(-12600), QString("GMT−3:30"));
        QCOMPARE(chitra::InfoPanel::offsetText(0), QString("GMT"));
    }

    void navHistoryKeepsHowPlacesWereReachedAndCapsLength() {
        chitra::NavHistory h;
        QVERIFY(!h.canGoBack() && !h.canGoForward());
        chitra::NavEntry grid;
        chitra::NavEntry map;
        map.view = "map";
        map.jump = true;
        h.navigate(grid, map);
        QCOMPARE(h.size(), 2);
        QVERIFY(h.canGoBack() && !h.canGoForward());
        QVERIFY(h.current()->jump);

        // Leaving a place saves where the user is in it, but not how they got there.
        chitra::NavEntry panned = map;
        panned.jump = false;
        panned.mapZoom = 9;
        auto back = h.back(panned);
        QVERIFY(back && back->view == "all");
        QVERIFY(h.canGoForward() && !h.canGoBack());
        QVERIFY(!h.back(*back));
        auto fwd = h.forward(*back);
        QVERIFY(fwd && fwd->jump);
        QCOMPARE(fwd->mapZoom, 9.0);

        // A new step drops the forward ones.
        h.back(*fwd);
        chitra::NavEntry favorites;
        favorites.view = "favorites";
        h.navigate(grid, favorites);
        QCOMPARE(h.size(), 2);
        QVERIFY(!h.canGoForward());
        QCOMPARE(h.current()->view, QString("favorites"));
        QVERIFY(!h.current()->jump);

        for (int i = 0; i < 3 * chitra::NavHistory::kMaxEntries; ++i)
            h.navigate(favorites, favorites);
        QCOMPARE(h.size(), chitra::NavHistory::kMaxEntries);
        QCOMPARE(h.index(), chitra::NavHistory::kMaxEntries - 1);
        QVERIFY(!h.forward(favorites));
    }

    void photoRowModelLocatesPlacesBeforeTheyLoad() {
        // Two days of three and two photos; only the first day has loaded.
        auto snap = std::make_shared<chitra::CatalogSnapshot>();
        snap->setSkeleton({{20250315, 3}, {20250310, 2}});
        QVector<chitra::LightAsset> assets;
        for (int i = 0; i < 5; ++i) {
            assets << fixtures::asset(QString("p%1").arg(i), {}, i < 3 ? 20250315 : 20250310, 1000000 - i * 1000);
        }
        chitra::GridPhotos loaded;
        for (int i = 0; i < 3; ++i) {
            loaded.add(assets[i]);
            snap->items[i] = loaded.items[i];
        }
        snap->text = loaded.text;
        snap->loaded = 3;
        chitra::PhotoRowModel model;
        model.resetSnapshot(snap);
        const auto locator = [&](int i) {
            return chitra::AssetLocator{"icloud|" + assets[i].assetId, assets[i].localDay, assets[i].captureEpochMs};
        };

        QVERIFY(model.isLoadedThrough(locator(1)));
        QCOMPARE(model.findAsset(locator(1)), 1);
        QVERIFY(!model.isLoadedThrough(locator(2))); // the next photo might share its time
        QVERIFY(!model.isLoadedThrough(locator(4)));
        QCOMPARE(model.indexNear(locator(4)), 3);    // its day, from the skeleton alone
        QCOMPARE(model.indexNear({QString(), 20250312, 0}), 3);   // a day that's gone: the next older one
        QCOMPARE(model.indexNear({QString(), 20240101, 0}), 4);   // older than everything
        QCOMPARE(model.indexNear({QString(), 20260101, 0}), 0);   // newer than everything
        QCOMPARE(model.indexNear({QString(), 20250315, 1000000 - 1500}), 2); // within a loaded day, by time
    }

    // Go to date (#41): the issue's forms and month names in the active language or
    // English are read; all-number forms other than year first are refused rather than
    // guessed, and a well-formed date that doesn't exist says why.
    // Each catalog's hint suggests dates the box accepts in that language (the language's
    // own month names, read with its locale): a year, a month and a day, and no other numbers.
    void goToDateExamplesParseInEveryLanguage() {
        const QString iso[] = {"2019", "2019-07", "2019-07-14"};
        const QHash<QString, QStringList> examples{
            {"en", {"2019", "Jul 2019", "14 July 2019"}},
            {"da", {"2019", "jul 2019", "14. juli 2019"}},
            {"de", {"2019", "Juli 2019", "14. Juli 2019"}},
            {"es", {"2019", "julio 2019", "14 julio 2019"}},
            {"fr", {"2019", "juillet 2019", "14 juillet 2019"}},
            {"it", {"2019", "luglio 2019", "14 luglio 2019"}},
            {"nl", {"2019", "juli 2019", "14 juli 2019"}},
            {"pt", {"2019", "julho 2019", "14 julho 2019"}},
            {"pt-BR", {"2019", "julho 2019", "14 julho 2019"}},
            {"ru", {"2019", "июль 2019", "14 июля 2019"}},
            {"ar", {"2019", "يوليو 2019", "14 يوليو 2019"}},
            {"hi", {"2019", "जुलाई 2019", "14 जुलाई 2019"}},
            // "2019年7月14日" isn't read (no spaces between its parts): the hint shows ISO dates.
            {"ja", {iso[0], iso[1], iso[2]}},
            {"ko", {iso[0], iso[1], iso[2]}},
            {"zh-CN", {iso[0], iso[1], iso[2]}},
            {"zh-TW", {iso[0], iso[1], iso[2]}},
        };
        const QString key = QStringLiteral("A year, month or day, like 2019, Jul 2019 or 14 July 2019");
        const QString folder = QFileInfo(sourcePath("src/i18n/en.json")).absolutePath();
        const QFileInfoList catalogs = QDir(folder).entryInfoList({"*.json"}, QDir::Files);
        QCOMPARE(examples.size(), catalogs.size());
        for (const QFileInfo &file : catalogs) {
            const QString code = file.completeBaseName();
            QVERIFY2(examples.contains(code), qPrintable(code + ": no examples listed here"));
            QString text = readCatalog(file.filePath()).value(key).toString();
            const QLocale locale = Translator::formatLocale(code);
            const QStringList &mine = examples[code];
            // A year, a month and a day; the day goes first: it contains the month and the year.
            for (int i = 2; i >= 0; --i) {
                const QString where = code + ": " + mine[i];
                QVERIFY2(text.contains(mine[i]), qPrintable(where + " isn't in the hint"));
                text.remove(mine[i]);
                const chitra::DateQuery q = chitra::parseDateQuery(mine[i], locale);
                QVERIFY2(q.kind == (i == 0 ? chitra::DateQuery::Year : i == 1 ? chitra::DateQuery::Month
                                                                            : chitra::DateQuery::Day),
                         qPrintable(where + " isn't read as a year, a month or a day, as its place says"));
                QCOMPARE(q.year, 2019);
                QCOMPARE(q.month, i == 0 ? 0 : 7);
                QCOMPARE(q.day, i == 2 ? 14 : 0);
            }
            QVERIFY2(std::none_of(text.cbegin(), text.cend(), [](QChar c) { return c.isDigit(); }),
                     qPrintable(code + ": the hint has a date not listed here: " + text));
        }
    }

    void dateQueryReadsOnlyUnambiguousDates() {
        using Q = chitra::DateQuery;
        const QLocale en(QLocale::English, QLocale::UnitedStates);
        const QLocale da(QLocale::Danish, QLocale::Denmark);
        const QLocale ar(QLocale::Arabic, QLocale::Egypt);
        const QLocale vi(QLocale::Vietnamese, QLocale::Vietnam);
        struct Case {
            QString text;
            QLocale locale;
            Q::Kind kind;
            int year = 0, month = 0, day = 0;
        };
        const QVector<Case> cases = {
            {"2019", en, Q::Year, 2019},
            {"2019-07", en, Q::Month, 2019, 7},
            {"Jul 2019", en, Q::Month, 2019, 7},
            {"2019-07-14", en, Q::Day, 2019, 7, 14},
            {"14 July 2019", en, Q::Day, 2019, 7, 14},
            {"July 14, 2019", en, Q::Day, 2019, 7, 14},
            {"  jul.   2019 ", en, Q::Month, 2019, 7},
            {"sept 2019", en, Q::Month, 2019, 9},
            {"2019-7-4", en, Q::Day, 2019, 7, 4},
            {"14. juli 2019", da, Q::Day, 2019, 7, 14},
            {"maj 2020", da, Q::Month, 2020, 5},
            {"okt. 2020", da, Q::Month, 2020, 10},
            {"May 2020", da, Q::Month, 2020, 5}, // English still reads under Danish
            {ar.monthName(7) + QString::fromUtf8(" ٢٠١٩"), ar, Q::Month, 2019, 7},
            {QString::fromUtf8("١٤ ") + ar.monthName(7) + QString::fromUtf8(" ٢٠١٩"), ar, Q::Day, 2019, 7, 14},
            // Month names with a space in them, and one that another starts with.
            {vi.monthName(7) + " 2019", vi, Q::Month, 2019, 7},
            {"14 " + vi.monthName(10) + " 2019", vi, Q::Day, 2019, 10, 14},
            {vi.monthName(1) + ", 2019", vi, Q::Month, 2019, 1},
            {"", en, Q::Empty},
            {"   ", en, Q::Empty},
            {"07/14/2019", en, Q::Unrecognized},
            {"14-07-2019", en, Q::Unrecognized},
            {"14.07.2019", en, Q::Unrecognized},
            {"19", en, Q::Unrecognized},
            {"July", en, Q::Unrecognized},
            {"14 July", en, Q::Unrecognized},
            {"ju 2019", en, Q::Unrecognized},
            {"July June 2019", en, Q::Unrecognized},
            {"2019 2020 July", en, Q::Unrecognized},
            {"last christmas", en, Q::Unrecognized},
            {"2019-13", en, Q::Invalid},
            {"2019-00", en, Q::Invalid},
            {"2019-02-29", en, Q::Invalid},
            {"30 February 2020", en, Q::Invalid},
            {"0000", en, Q::Invalid},
        };
        QVERIFY2(vi.monthName(10).contains(' ') && vi.monthName(10).startsWith(vi.monthName(1)),
                 qPrintable(vi.monthName(10))); // the case the multiword rows above stand for
        for (const Case &c : cases) {
            const Q q = chitra::parseDateQuery(c.text, c.locale);
            QVERIFY2(q.kind == c.kind, qPrintable(QString("%1: kind %2").arg(c.text).arg(int(q.kind))));
            if (q.isValid())
                QVERIFY2(q.year == c.year && q.month == c.month && q.day == c.day, qPrintable(c.text));
        }

        // Read back in the locale, and the reason a date doesn't exist.
        const auto describe = [](const QString &text, const QLocale &locale) {
            return chitra::describeDateQuery(chitra::parseDateQuery(text, locale), locale);
        };
        QCOMPARE(describe("jul 2019", en), QString("July 2019"));
        QCOMPARE(describe("jul 2019", da), QString("juli 2019"));
        QCOMPARE(describe("2019-07-14", en), en.toString(QDate(2019, 7, 14), QLocale::LongFormat));
        QCOMPARE(describe("2019", en), QString("2019"));
        QCOMPARE(describe("30 February 2020", en), QString("February 2020 has no day 30"));
        QCOMPARE(describe("2019-07-00", en), QString("July 2019 has no day 0"));
        QCOMPARE(describe("2019-13", en), QString("Months run from 1 to 12"));
        QCOMPARE(describe("July", en), QString("A year, month or day, like 2019, Jul 2019 or 14 July 2019"));
        // Months read back as the grid labels them: year first where the language puts it
        // first, and the month's standalone name (Russian "июль", not "июля").
        const QLocale ja(QLocale::Japanese, QLocale::Japan);
        const QLocale ru(QLocale::Russian, QLocale::Russia);
        QCOMPARE(describe("2019-07", ja), QString("2019年7月"));
        QCOMPARE(describe("2019-07", QLocale(QLocale::Chinese, QLocale::China)), QString("2019年7月"));
        QCOMPARE(describe("2019-07", QLocale(QLocale::Korean, QLocale::SouthKorea)), QString("2019년 7월"));
        QCOMPARE(describe("2019-02-30", ja), QString("2019年2月 has no day 30"));
        QCOMPARE(describe("июля 2019", ru), QString("июль 2019"));

        // The period each form covers.
        const Q feb = chitra::parseDateQuery("Feb 2020", en);
        QCOMPARE(feb.firstLocalDay(), 20200201);
        QCOMPARE(feb.lastLocalDay(), 20200229);
        const Q year = chitra::parseDateQuery("2019", en);
        QCOMPARE(year.firstLocalDay(), 20190101);
        QCOMPARE(year.lastLocalDay(), 20191231);
        const Q day = chitra::parseDateQuery("2019-07-14", en);
        QCOMPARE(day.firstLocalDay(), 20190714);
        QCOMPARE(day.lastLocalDay(), 20190714);
    }

    // Go to date at 300k: the oldest day on or after the target, its first photo in grid
    // order, from the day skeleton alone; past the newest photo, the newest one. Undated
    // photos (local_day 0, last in the grid) never match.
    void photoRowModelGoesToDateAt300k() {
        constexpr int kDated = 300000;
        constexpr int kUndated = 500;
        QVector<chitra::LightAsset> items;
        items.reserve(kDated + kUndated);
        // Uneven days with gaps of up to two days, over ~13 years.
        QDate day(2026, 12, 9);
        int dayIndex = 0;
        while (items.size() < kDated) {
            const int perDay = qMin(1 + (dayIndex * 37) % 120, kDated - int(items.size()));
            for (int k = 0; k < perDay; ++k) {
                auto a = fixtures::asset(QString::number(items.size()), {}, dayNumber(day),
                                         qint64(dayIndex) * -86400000LL - k);
                items.push_back(std::move(a));
            }
            day = day.addDays(-1 - (dayIndex % 3));
            ++dayIndex;
        }
        for (int k = 0; k < kUndated; ++k) {
            auto a = fixtures::asset(QStringLiteral("undated-%1").arg(k), {}, 0, -k);
            items.push_back(std::move(a));
        }
        chitra::PhotoRowModel model;
        model.setColumns(6);
        model.setAssets(items);
        QCOMPARE(model.totalAssets(), kDated + kUndated);
        const QDate oldest = QDate::fromString(QString::number(items[kDated - 1].localDay), "yyyyMMdd");
        QVERIFY(oldest.isValid() && oldest.year() < 2015);

        // Every target from before the oldest photo to after the newest, by brute force.
        const auto expected = [&](int target, bool *earlier) {
            *earlier = false;
            int found = -1;
            for (int i = 0; i < kDated; ++i) {
                if (items[i].localDay >= target && (i == 0 || items[i].localDay != items[i - 1].localDay))
                    found = i; // the first photo of each day still on or after the target
            }
            if (found < 0) {
                *earlier = true;
                return 0;
            }
            return found;
        };
        QVector<int> targets;
        for (QDate d = oldest.addDays(-3); d <= QDate(2026, 12, 12); d = d.addDays(97))
            targets << dayNumber(d);
        targets << dayNumber(oldest) << dayNumber(oldest.addDays(1)) << 20261209 << 20261210 << 20261208 << 20000101;
        for (int target : targets) {
            bool wantEarlier = false;
            const int want = expected(target, &wantEarlier);
            bool earlier = true;
            QCOMPARE(model.indexOnOrAfterDay(target, &earlier), want);
            QCOMPARE(earlier, wantEarlier);
            QVERIFY(model.assetRef(want).localDay > 0);
        }
        bool earlier = false;
        QCOMPARE(model.indexOnOrAfterDay(20300101, &earlier), 0);
        QVERIFY(earlier);

        // The lookup is a binary search over days: thousands per frame at 300k.
        QElapsedTimer timer;
        timer.start();
        qint64 sum = 0;
        for (int i = 0; i < 10000; ++i)
            sum += model.indexOnOrAfterDay(dayNumber(oldest.addDays(i % 4700)));
        QVERIFY(sum > 0);
#ifdef NDEBUG
        QVERIFY2(timer.elapsed() < kLayoutBlowupGuardMs,
                 qPrintable(QStringLiteral("10k go-to-date lookups at 300k took %1 ms").arg(timer.elapsed())));
#endif

        // A view of only undated photos, and an empty one, have nowhere to go.
        chitra::PhotoRowModel undated;
        undated.setAssets(items.mid(kDated));
        QCOMPARE(undated.indexOnOrAfterDay(20190101), -1);
        chitra::PhotoRowModel empty;
        QCOMPARE(empty.indexOnOrAfterDay(20190101), -1);
    }

    // Go to date through the backend: focus by asset identity in Days, All, Months (which
    // opens Days) and an album; the grid is asked to show the day's heading; a miss says
    // where it landed; a date that isn't one changes nothing; Back returns.
    void backendGoToDateFocusesThePhotoInEveryView() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        // 2024-02-10 .. 2025-03-15, three photos a day, with July 2024 left out.
        QVector<SyncRow> rows;
        for (const SyncRow &r : syncRows("go", QDate(2025, 3, 15), 400, 3)) {
            if (r.localDay / 100 != 202407)
                rows.push_back(r);
        }
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto idOn = [&](int localDay) {
            for (const SyncRow &r : rows)
                if (r.localDay == localDay)
                    return r.id; // k = 0, the latest that day: first in grid order
            return QString();
        };
        // Recently Added and Edited filter but keep capture order: added most recently is
        // the oldest photo here, so a view sorted by added time would fail the lookups.
        const QByteArray now = QByteArray::number(QDateTime::currentMSecsSinceEpoch());
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET added_epoch_ms = " + now + " - 3000 WHERE asset_id = '" + idOn(20250301).toUtf8() + "';"
            "UPDATE assets SET added_epoch_ms = " + now + " - 2000 WHERE asset_id = '" + idOn(20241105).toUtf8() + "';"
            "UPDATE assets SET added_epoch_ms = " + now + " - 1000 WHERE asset_id = '" + idOn(20240610).toUtf8() + "';"
            "UPDATE assets SET has_adjustments = 1 WHERE asset_id IN ('" + idOn(20240301).toUtf8() + "', '"
            + idOn(20240901).toUtf8() + "');"));
        QVERIFY(execSql(dbPath,
            "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'trip', 'album', 'Trip');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'trip', '" + idOn(20240901).toUtf8()
            + "'), ('icloud', 'trip', '" + idOn(20240620).toUtf8() + "');"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE(model->loadedCount(), int(rows.size()));
        QSignalSpy positions(&backend, &chitra::Backend::navigationPositionRequested);
        const auto focusedId = [&] { return model->compositeKeyAt(backend.focusedIndex()).section('|', 1); };
        const auto headerRowOf = [&](int index) {
            const int row = model->rowForAssetIndex(index);
            return model->rowAt(row - 1).isHeader ? row - 1 : row;
        };
        backend.setFocusedIndex(5);

        // Days: the day itself, with its heading at the top and no notice.
        QVERIFY(backend.goToDate("2024-06-10"));
        QCOMPARE(focusedId(), idOn(20240610));
        QCOMPARE(positions.count(), 1);
        QCOMPARE(positions.last().at(0).toInt(), headerRowOf(backend.focusedIndex()));
        QVERIFY(model->rowAt(positions.last().at(0).toInt()).isHeader);
        QVERIFY(backend.noticeMessage().isEmpty());
        // A year starts at its first day with photos; a month with none, at the next day.
        QVERIFY(backend.goToDate("2019"));
        QCOMPARE(focusedId(), idOn(20240210));
        QVERIFY(backend.noticeMessage().isEmpty() == false); // nothing from 2019
        backend.clearNotice();
        QVERIFY(backend.goToDate("Jul 2024"));
        QCOMPARE(focusedId(), idOn(20240801));
        QVERIFY(!backend.noticeMessage().isEmpty());
        backend.clearNotice();
        QVERIFY(backend.goToDate("2024"));
        QCOMPARE(focusedId(), idOn(20240210));
        QVERIFY(backend.noticeMessage().isEmpty());
        // Past the newest photo: the newest, and say so.
        QVERIFY(backend.goToDate("2031-01-01"));
        QCOMPARE(focusedId(), idOn(20250315));
        QCOMPARE(backend.focusedIndex(), 0);
        QVERIFY(!backend.noticeMessage().isEmpty());
        // The next jump replaces that notice: one that lands on its day clears it.
        QVERIFY(backend.goToDate("2024-06-10"));
        QVERIFY(backend.noticeMessage().isEmpty());
        // An error that is up stays up: the notice would replace it unread.
        backend.reportPlaybackError("boom");
        const QString error = backend.errorMessage();
        QVERIFY(!error.isEmpty());
        QVERIFY(backend.goToDate("2019"));
        QCOMPARE(focusedId(), idOn(20240210));
        QCOMPARE(backend.errorMessage(), error);
        backend.clearNotice();
        QVERIFY(backend.errorMessage().isEmpty());

        // Not a date: nothing moves and no history step is added.
        const int before = backend.focusedIndex();
        const int signalsBefore = positions.count();
        QVERIFY(!backend.goToDate("2024-02-30"));
        QVERIFY(!backend.goToDate("07/14/2024"));
        QCOMPARE(backend.focusedIndex(), before);
        QCOMPARE(positions.count(), signalsBefore);
        QVERIFY(!backend.describeDate("2024-02-30").value("valid").toBool());
        QVERIFY(backend.describeDate("2024-02-30").value("error").toBool());
        QVERIFY(!backend.describeDate("").value("error").toBool());
        QVERIFY(backend.describeDate("Jul 2024").value("valid").toBool());

        // Back retraces the jumps: before 2019, 10 June 2024; before that, the newest photo.
        backend.goBack();
        QTRY_COMPARE(focusedId(), idOn(20240610));
        backend.goBack();
        QTRY_COMPARE(focusedId(), idOn(20250315));

        // All Photos (no headings): the row holding the photo.
        backend.setGridGranularity("all");
        QVERIFY(backend.goToDate("2024-11-05"));
        QCOMPARE(focusedId(), idOn(20241105));
        QCOMPARE(positions.last().at(0).toInt(), model->rowForAssetIndex(backend.focusedIndex()));

        // Months opens Days at the photo, as a month card does.
        backend.setGridGranularity("months");
        QVERIFY(backend.goToDate("14 September 2024"));
        QCOMPARE(backend.gridGranularity(), QString("days"));
        QCOMPARE(focusedId(), idOn(20240914));
        QCOMPARE(positions.last().at(0).toInt(), headerRowOf(backend.focusedIndex()));
        backend.goBack();
        QCOMPARE(backend.gridGranularity(), QString("months"));

        // Recently Added and Edited: their own photos, by capture date.
        backend.setGridGranularity("days");
        // Until the view's first photos arrive the old view's still show: no jump into those.
        backend.setView("recent");
        QVERIFY(backend.viewLoading());
        const int positionsBefore = positions.count();
        QVERIFY(!backend.goToDate("2024-07"));
        QCOMPARE(positions.count(), positionsBefore);
        QTRY_VERIFY(!backend.viewLoading());
        QCOMPARE(backend.totalCount(), 3);
        QVERIFY(backend.goToDate("2024-07"));
        QCOMPARE(focusedId(), idOn(20241105));
        QVERIFY(backend.goToDate("2024-11-06"));
        QCOMPARE(focusedId(), idOn(20250301));
        QVERIFY(backend.goToDate("June 2024"));
        QCOMPARE(focusedId(), idOn(20240610));
        backend.clearNotice();
        backend.setView("edited");
        QTRY_COMPARE(backend.totalCount(), 2);
        QVERIFY(backend.goToDate("2024-05"));
        QCOMPARE(focusedId(), idOn(20240901));
        QVERIFY(backend.goToDate("2024-03-01"));
        QCOMPARE(focusedId(), idOn(20240301));
        QVERIFY(backend.goToDate("2025"));
        QCOMPARE(focusedId(), idOn(20240901)); // nothing since: the newest, earlier
        backend.clearNotice();
        backend.setView("all");
        QTRY_COMPARE(backend.totalCount(), int(rows.size())); // the album below also has two

        // An album: its own photos only.
        backend.openAlbum("icloud", "trip");
        QTRY_COMPARE(backend.totalCount(), 2);
        QVERIFY(backend.goToDate("2024-06-01"));
        QCOMPARE(focusedId(), idOn(20240620));
        QVERIFY(!backend.noticeMessage().isEmpty()); // landed on a later day
        backend.clearNotice();
        QVERIFY(backend.goToDate("2024-10"));
        QCOMPARE(focusedId(), idOn(20240901)); // nothing since: the newest, earlier
        QVERIFY(!backend.noticeMessage().isEmpty());
    }

    // A view whose photos have no date: go to date says so, and nothing moves.
    void backendGoToDateWithOnlyUndatedPhotos() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("undated", QDate(2024, 5, 1), 2, 2)));
        QVERIFY(execSql(dbPath, "UPDATE assets SET local_day = 0;"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 4);
        backend.setFocusedIndex(1);
        QSignalSpy positions(&backend, &chitra::Backend::navigationPositionRequested);
        QVERIFY(!backend.canGoBack());

        QVERIFY(backend.goToDate("2024"));
        QCOMPARE(backend.focusedIndex(), 1);
        QCOMPARE(positions.count(), 0);
        QVERIFY(!backend.canGoBack());
        QCOMPARE(backend.noticeMessage(), QString("No photos here have a date."));
    }

    // Go to date during a startup load, onto a photo that hasn't loaded yet: the Info panel
    // and favorite/delete hear about it once it has, and leaving before then still lets
    // Back return to it.
    void backendGoToDateBeforeThePhotoHasLoaded() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("late", QDate(2025, 3, 15), 1000, 3);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        FakeFilePicker picker;
        {
            chitra::Backend backend(opts, &picker);
            chitra::PhotoRowModel *model = backend.rowModel();
            QCOMPARE(model->totalAssets(), int(rows.size()));
            // The rest arrive in chunks, through the event loop once the constructor returns.
            QVERIFY(model->loadedCount() < model->totalAssets());
            QSignalSpy focus(&backend, &chitra::Backend::focusChanged);

            QVERIFY(backend.goToDate("2022-07-01"));
            const int index = backend.focusedIndex();
            QVERIFY(!model->isLoaded(index));
            QCOMPARE(model->localDayAt(index), 20220701);
            const int signalsBefore = focus.count();
            QTRY_COMPARE(model->loadedCount(), int(rows.size()));
            QVERIFY(focus.count() > signalsBefore);
            QCOMPARE(model->compositeKeyAt(index), QString("icloud|late-0988-000"));
        }

        // Again from a fresh start, leaving for Favorites before the photo loads.
        chitra::Backend again(opts, &picker);
        QVERIFY(again.rowModel()->loadedCount() < again.rowModel()->totalAssets());
        QVERIFY(again.goToDate("2022-07-01"));
        QVERIFY(!again.rowModel()->isLoaded(again.focusedIndex()));
        again.setView("favorites");
        QTRY_COMPARE(again.activeView(), QString("favorites"));
        again.goBack();
        QCOMPARE(again.activeView(), QString("all"));
        QTRY_COMPARE(again.rowModel()->loadedCount(), int(rows.size()));
        QTRY_COMPARE(again.rowModel()->compositeKeyAt(again.focusedIndex()), QString("icloud|late-0988-000"));
    }

    // #478: Back to a grid whose top photo comes after the first part of the load. Its place in
    // its day puts it there at once, and the photo itself decides when it has loaded.
    void backReturnsToAPhotoBeyondTheFirstPart_data() {
        QTest::addColumn<QString>("change"); // while away
        QTest::addColumn<bool>("moves");     // once the photo has loaded
        QTest::addColumn<bool>("exact");
        QTest::newRow("nothing changed") << "" << false << true;
        QTest::newRow("a newer photo that day is gone") << "newer" << true << true;
        QTest::newRow("the photo is gone") << "top" << true << false;
    }
    void backReturnsToAPhotoBeyondTheFirstPart() {
        QFETCH(QString, change);
        QFETCH(bool, moves);
        QFETCH(bool, exact);
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("far", QDate(2026, 11, 30), 100, 30))); // 3,000 photos
        QSemaphore rest;
        std::atomic<bool> held = false;
        opts.afterLoaderFirstPart = [&] { if (held) rest.acquire(); };
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        const auto release = qScopeGuard([&] { rest.release(100); });
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE(model->loadedCount(), 3000);
        model->setColumns(5);
        const int top = 2500 + 15; // the fourth row of its day
        const int row = model->rowForAssetIndex(top);
        const QString key = model->compositeKeyAt(top);
        QCOMPARE(model->rowAt(row).startIndex, top);
        backend.noteViewportTop(row, 2026, 9, 37);
        backend.setView("favorites");
        QTRY_VERIFY(backend.activeView() == "favorites" && !backend.viewLoading());
        if (!change.isEmpty()) {
            const int gone = change == "top" ? top : top - 15; // read from the other view's catalog
            const QString id = QString("far-%1-%2").arg(gone / 30, 4, 10, QChar('0')).arg(gone % 30, 3, 10, QChar('0'));
            QVERIFY(execSql(dbPath, QString("DELETE FROM assets WHERE asset_id = '%1';").arg(id).toUtf8()));
        }

        held = true;
        QSignalSpy positions(&backend, &chitra::Backend::navigationPositionRequested);
        backend.goBack();
        QTRY_VERIFY(backend.activeView() == "all" && !backend.viewLoading());
        QVERIFY(!model->isLoaded(top));
        QCOMPARE(positions.count(), 1);
        QCOMPARE(positions.at(0).at(0).toInt(), row);
        QCOMPARE(positions.at(0).at(4).toReal(), 37.0);
        QCOMPARE(positions.at(0).at(5).toBool(), false);
        backend.noteViewportTop(row, 2026, 9, 37); // as the window says once it is there
        held = false;
        rest.release(100);
        QTRY_COMPARE(model->loadedCount(), change.isEmpty() ? 3000 : 2999);
        QCoreApplication::processEvents();
        QCOMPARE(positions.count(), moves ? 2 : 1);
        if (exact) {
            QCOMPARE(positions.last().at(0).toInt(), model->rowForAssetIndex(model->indexForKey(key)));
            QCOMPARE(positions.last().at(4).toReal(), 37.0);
        } else {
            QVERIFY(model->rowAt(positions.last().at(0).toInt()).localDay == 20260908);
            QCOMPARE(positions.last().at(4).toReal(), 0.0);
        }
        if (moves)
            QCOMPARE(positions.last().at(5).toBool(), true);
    }

    // #671: Ctrl+click takes the current photo along if the user put the focus there, also on one
    // that hadn't loaded yet, but not where a date jump left it, even if they had picked it before.
    void ctrlClickKnowsWhoMovedTheFocus() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("far", QDate(2026, 11, 30), 100, 30)));
        QSemaphore rest;
        opts.afterLoaderFirstPart = [&] { rest.acquire(); };
        chitra::Backend backend(opts, new FakeFilePicker);
        const auto release = qScopeGuard([&] { rest.release(100); });
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_VERIFY(model->loadedCount() > 0);
        const int last = 2999;
        QVERIFY(!model->isLoaded(last));
        backend.moveFocusEnd();
        QCOMPARE(backend.focusedIndex(), last);
        rest.release(100);
        QTRY_COMPARE(model->loadedCount(), last + 1);
        QCoreApplication::processEvents();
        backend.toggleSelectedWithCurrent(0);
        QCOMPARE(backend.selectedCount(), 2);
        QVERIFY(backend.isSelected(0) && backend.isSelected(last));
        backend.clearSelection();

        const auto jumps = {std::function<void()>([&] { backend.jumpToYearMonth(2026, 10); }),
                            std::function<void()>([&] { QVERIFY(backend.goToDate("2026-10-31")); })};
        for (const auto &jump : jumps) {
            jump();
            const int first = backend.focusedIndex();
            backend.pickIndex(first);
            jump(); // to where the focus already is
            QCOMPARE(backend.focusedIndex(), first);
            backend.toggleSelectedWithCurrent(first + 1);
            QCOMPARE(backend.selectedCount(), 1);
            backend.clearSelection();
            backend.pickIndex(first);
            backend.jumpToYearMonth(2026, 9);
            QVERIFY(backend.focusedIndex() != first);
            jump(); // and back
            QCOMPARE(backend.focusedIndex(), first);
            backend.toggleSelectedWithCurrent(first + 1);
            QCOMPARE(backend.selectedCount(), 1);
            backend.clearSelection();
        }
    }

    void backendHistoryReturnsToPhotosPlacesAndGridPositions() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        // More photos than the first part of a load: Back has to wait for later chunks.
        const QVector<SyncRow> rows = syncRows("nav", QDate(2025, 3, 15), 500, 5);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath,
            "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'al1', 'album', 'Lisbon 2025');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'al1', '" + rows[0].id.toUtf8()
            + "'), ('icloud', 'al1', '" + rows[1].id.toUtf8() + "');"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        std::unique_ptr<chitra::MapTileProvider> tiles(backend.createMapTileProvider());
        auto detach = qScopeGuard([&backend] { backend.detachMapTileProvider(); });
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE(model->loadedCount(), 2500);
        QVERIFY(!backend.canGoBack() && !backend.canGoForward());
        const auto key = [&](int i) { return "icloud|" + rows[i].id; };
        const auto viewerKey = [&] { return backend.viewerAsset().value("compositeKey").toString(); };

        // A photo deep in the library, then its place on the map.
        backend.openViewer(2398);
        backend.stepViewer(1);
        QCOMPARE(viewerKey(), key(2399));
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("all"));
        QVERIFY(!backend.backOffered()); // opening a photo isn't a jump out of its context
        backend.showOnMap(38.7139, -9.1334);
        QCOMPARE(backend.activeView(), QString("map"));
        QVERIFY(!backend.viewerOpen());
        QVERIFY(backend.backOffered());
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("photo"));
        QVERIFY(backend.backTarget().value("thumbUrl").toString().startsWith("image://chitra/thumb/"));

        // Back: the photo shows at once, then rejoins its grid (←/→) once that has loaded.
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("all"));
        QVERIFY(backend.viewerOpen());
        QCOMPARE(viewerKey(), key(2399));
        QTRY_COMPARE(backend.viewerTotalCount(), 2500);
        QCOMPARE(backend.viewerIndex(), 2399);
        QCOMPARE(backend.focusedIndex(), 2399);
        QVERIFY(!backend.backOffered());
        QVERIFY(backend.canGoForward());
        backend.stepViewer(1);
        QCOMPARE(viewerKey(), key(2400));

        // Forward: the same place on the map, still offering the way back.
        backend.goForward();
        QCOMPARE(backend.activeView(), QString("map"));
        QVERIFY(!backend.viewerOpen());
        QVERIFY(backend.backOffered());
        QCOMPARE(qRound(backend.mapController()->centerLat() * 1000), 38714);
        QCOMPARE(qRound(backend.mapController()->centerLon() * 1000), -9133);

        // Back to the photo you were on, and back again to the grid on that photo.
        backend.goBack();
        QTRY_COMPARE(backend.viewerTotalCount(), 2500);
        QCOMPARE(viewerKey(), key(2400));
        backend.goBack();
        QVERIFY(!backend.viewerOpen());
        QCOMPARE(model->compositeKeyAt(backend.focusedIndex()), key(2400));
        QVERIFY(!backend.canGoBack());
        QVERIFY(backend.canGoForward());

        // The grid's position comes back by photo after a round trip through an album: the same row,
        // not its day's heading above it, and as far scrolled past the top.
        const int topRow = model->rowForAssetIndex(1500);
        QVERIFY(!model->rowAt(topRow).isHeader && model->rowAt(topRow - 1).isHeader);
        backend.noteViewportTop(topRow, 2024, 6, 12.5);
        backend.openAlbum("icloud", "al1");
        QVERIFY(!backend.canGoForward()); // a new step drops the forward ones
        QTRY_COMPARE(backend.totalCount(), 2);
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("all"));
        QSignalSpy positions(&backend, &chitra::Backend::navigationPositionRequested);
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("all"));
        QTRY_COMPARE(model->loadedCount(), 2500);
        QTRY_COMPARE(model->compositeKeyAt(backend.focusedIndex()), key(2400));
        QCOMPARE(positions.count(), 1);
        QCOMPARE(positions.at(0).at(0).toInt(), topRow);
        QCOMPARE(positions.at(0).at(4).toReal(), 12.5);
        backend.goForward();
        QCOMPARE(backend.activeAlbumId(), QString("al1"));
        QTRY_COMPARE(backend.totalCount(), 2);
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("all"));

        // From Places, a photo comes back with the list it was opened from.
        backend.openMap();
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("album"));
        QCOMPARE(backend.backTarget().value("title").toString(), QString("Lisbon 2025"));
        backend.openViewerForKeys({key(5), key(6), key(7)}, 1);
        QCOMPARE(backend.viewerTotalCount(), 3);
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("places"));
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("map"));
        QVERIFY(!backend.viewerOpen());
        backend.goForward();
        QVERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerTotalCount(), 3);
        QCOMPARE(backend.viewerIndex(), 1);
        QCOMPARE(viewerKey(), key(6));
    }

    void infoPanelReformatsDatesOnLanguageChange() {
        const QLocale savedDefault;
        const auto restore = qScopeGuard([savedDefault] { QLocale::setDefault(savedDefault); });

        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString dbPath = dir.filePath("data/catalog.db");
        auto a = fixtures::asset(QStringLiteral("p1"), QStringLiteral("IMG_1.JPG"), 20261205,
                                 QDateTime(QDate(2026, 12, 5), QTime(14, 30), QTimeZone::UTC).toMSecsSinceEpoch());
        a.width = 4000;
        a.height = 3000;
        a.addedEpochMs = QDateTime(QDate(2026, 12, 6), QTime(9, 0), QTimeZone::UTC).toMSecsSinceEpoch();
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({QStringLiteral("icloud"), QStringLiteral("icloud"), QStringLiteral("iCloud"), QStringLiteral("{}"), 0, 0}));
            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), {a}));
            QVERIFY(db.upsertAlbum({QStringLiteral("icloud"), QStringLiteral("alb-1"), QStringLiteral("PrimarySync"),
                                    QStringLiteral("album"), QStringLiteral("Trips"), QString(), 0, true, a.assetId, 1}));
        }
        QVERIFY(execSql(dbPath,
                        "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'alb-1', 'p1');"));

        QLocale::setDefault(QLocale(QStringLiteral("en_US")));
        chitra::Backend::Options opts = backendOptions(dir);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), 1);
        backend.openViewer(0);
        chitra::InfoPanel *info = backend.info();
        info->setOpen(true);
        const auto album = [&] { return info->details().value("albums").toList().value(0).toMap().value("name").toString(); };
        QTRY_VERIFY(info->details().value(QStringLiteral("ready")).toBool());
        QCOMPARE(album(), QString("Trips"));
        const QString enDate = info->details().value(QStringLiteral("dateText")).toString();
        const QString enViewerDate = backend.viewerAsset().value(QStringLiteral("dateText")).toString();

        // Simulate thumbnailArrived() evicting m_fetched right before a live language change:
        // Backend::reformatDates() emits viewerChanged() without resetting the Info subject, so
        // published fetched fields (ready, albums) stay intact while both viewer and Info dates reformat.
        info->thumbnailArrived(a.compositeKey());
        QLocale::setDefault(QLocale(QStringLiteral("ja_JP")));
        backend.reformatDates();
        const QString jaDate = info->details().value(QStringLiteral("dateText")).toString();
        const QString jaViewerDate = backend.viewerAsset().value(QStringLiteral("dateText")).toString();
        QVERIFY2(jaDate != enDate, qPrintable(enDate + " vs " + jaDate));
        QVERIFY2(jaDate.contains(QStringLiteral("2026")), qPrintable(jaDate));
        QVERIFY2(jaViewerDate != enViewerDate, qPrintable(enViewerDate + " vs " + jaViewerDate));
        QVERIFY(info->details().value(QStringLiteral("ready")).toBool());
        QCOMPARE(album(), QString("Trips"));

        chitra::LightAsset b = a;
        b.assetId = QStringLiteral("p2");
        b.captureEpochMs = QDateTime(QDate(2026, 12, 10), QTime(10, 0), QTimeZone::UTC).toMSecsSinceEpoch();
        chitra::GridPhotos both;
        both.add(a);
        both.add(b);
        info->setSelection(both);
        const QString jaRange = info->details().value(QStringLiteral("dateRange")).toString();
        QLocale::setDefault(QLocale(QStringLiteral("de_DE")));
        info->reformatDates();
        const QString deRange = info->details().value(QStringLiteral("dateRange")).toString();
        QVERIFY2(deRange != jaRange, qPrintable(jaRange + " vs " + deRange));
    }

    // #790: only what lies outside the photos' rounded corners is painted.
    void photoCornersPaintOnlyTheCorners() {
        const QColor page("#1a1b26");
        for (const qreal dpr : {1.0, 1.5, 2.0}) {
            const QImage strip = photocorners::strip(3, 100, 4, 4, dpr, page);
            QCOMPARE(strip.size(), QSize(qCeil(308 * dpr), qCeil(4 * dpr)));
            const auto at = [&](qreal x, qreal y) { return strip.pixelColor(int(x * dpr), int(y * dpr)); };
            for (const qreal left : {0.0, 104.0, 208.0}) {
                QCOMPARE(at(left, 0), page);
                QCOMPARE(at(left + 99.9, 0), page);
                QCOMPARE(at(left + 50, 0).alpha(), 0);
                QCOMPARE(at(left + 5, 3).alpha(), 0);
            }
            QCOMPARE(at(102, 0).alpha(), 0); // the gap is left to the page
        }
        PhotoCornersProvider provider;
        QSize size;
        QCOMPARE(provider.requestImage("3/100/4/4/2/1a1b26", &size, {}), photocorners::strip(3, 100, 4, 4, 2, page));
        QCOMPARE(size, QSize(616, 8));
        for (const char *id : {"", "3/100/4/4/2", "0/100/4/4/2/1a1b26", "3/100/4/0/2/1a1b26", "3/100/4/4/2/nocolor", "1000/4096/4/4/8/1a1b26"})
            QVERIFY2(provider.requestImage(id, &size, {}).isNull(), id);
    }

    void dynamicGridSizingAndZoomPersistence() {
        using namespace chitra::grid;

        // Dynamic baseline stays anchored at 168px on standard 1080p/laptop sizes and grows
        // on wider / higher-resolution monitors (1440p, 4K@1.5x, ultrawide).
        const int baseLaptop = dynamicBaseTileWidth(false, 828, 1440, 2.0);
        const int base1080 = dynamicBaseTileWidth(false, 828, 1920, 1.0);
        const int base4k = dynamicBaseTileWidth(false, 2268, 2560, 1.5);
        const int baseUltra = dynamicBaseTileWidth(false, 3148, 3440, 1.0);
        QCOMPARE(base1080, 168);
        QVERIFY(baseLaptop < base1080);
        QVERIFY(base1080 < base4k);
        QVERIFY(base4k < baseUltra);

        // Dense All Photos baseline stays noticeably denser than Days on every monitor.
        QVERIFY(dynamicBaseTileWidth(true, 1600, 1920, 1.0) < dynamicBaseTileWidth(false, 1600, 1920, 1.0));
        QVERIFY(dynamicBaseTileWidth(true, 2268, 2560, 1.5) < base4k);

        // Standard window resize sequences change column counts across every step.
        for (const double scrW : {800.0, 1280.0, 1920.0, 2560.0}) {
            const QList<double> widths = {1400, 760, 1700, 1000, 1400};
            int prevCols = -1;
            for (const double winW : widths) {
                const double usable = qMax(200.0, winW - 292.0);
                const Metrics m = computeMetrics(false, usable, scrW, 1.0, 1.0);
                QVERIFY2(m.columns != prevCols, qPrintable(QString("scr=%1 win=%2 stuck at %3").arg(scrW).arg(winW).arg(m.columns)));
                prevCols = m.columns;
            }
        }

        // While the width changes, the held count stays and the tiles stretch to fill the pane, also
        // past the count that would fit it at most: the densest zoom changed columns at every few pixels.
        for (const bool dense : {false, true}) {
            for (int usable = 500; usable <= 2400; usable += 7) {
                const int columns = computeMetrics(dense, usable * 1.4, 1920, 1.0, 0.1).columns;
                const Metrics held = computeMetrics(dense, usable, 1920, 1.0, 0.1, columns);
                QCOMPARE(held.columns, columns);
                const int used = held.columns * held.tileSize + (held.columns - 1) * held.tileGap;
                QVERIFY2(used <= usable && used > usable - held.columns, qPrintable(QString::number(usable)));
            }
        }

        // Between the sidebar and the Info panel of a narrow window, the tiles still fit the pane
        // rather than running under the timeline.
        for (const bool dense : {false, true}) {
            for (int usable = 96; usable <= 260; ++usable) {
                const Metrics m = computeMetrics(dense, usable, 1920, 1.0, 1.0);
                QVERIFY2(m.columns >= 2 && m.columns * m.tileSize + (m.columns - 1) * m.tileGap <= usable,
                         qPrintable(QStringLiteral("%1 x %2 in %3").arg(m.columns).arg(m.tileSize).arg(usable)));
            }
        }

        // Stepped column navigation has no dead steps from minColumns to maxColumns and back,
        // and opposite steps (+ / -) are exact inverses across the canonical column ladder.
        {
            const double usable = 1200.0;
            const Metrics start = computeMetrics(false, usable, 1920.0, 1.0, 1.0);
            int cur = start.columns;
            int guard = 0;
            while (int next = steppedColumns(cur, 1, start.minColumns, start.maxColumns)) {
                QVERIFY(next < cur);
                const double z = zoomForColumns(false, next, usable, 1920.0, 1.0);
                QCOMPARE(computeMetrics(false, usable, 1920.0, 1.0, z).columns, next);
                cur = next;
                QVERIFY(++guard < 30);
            }
            QCOMPARE(cur, start.minColumns);
            QCOMPARE(steppedColumns(cur, 1, start.minColumns, start.maxColumns), 0);

            guard = 0;
            QList<int> ladder;
            ladder.append(cur);
            while (int next = steppedColumns(cur, -1, start.minColumns, start.maxColumns)) {
                QVERIFY(next > cur);
                const double z = zoomForColumns(false, next, usable, 1920.0, 1.0);
                QCOMPARE(computeMetrics(false, usable, 1920.0, 1.0, z).columns, next);
                cur = next;
                ladder.append(cur);
                QVERIFY(++guard < 30);
            }
            QCOMPARE(cur, start.maxColumns);
            QCOMPARE(steppedColumns(cur, -1, start.minColumns, start.maxColumns), 0);

            // Walking back up the ladder hits the exact same rungs in reverse (strict inverse).
            for (int i = ladder.size() - 1; i > 0; --i) {
                QCOMPARE(steppedColumns(ladder[i], 1, start.minColumns, start.maxColumns), ladder[i - 1]);
                QCOMPARE(steppedColumns(ladder[i - 1], -1, start.minColumns, start.maxColumns), ladder[i]);
            }
        }

        // Columns held through a width change can be outside the limits: a step goes to the nearest one.
        QCOMPARE(steppedColumns(24, 1, 3, 22), 22);
        QCOMPARE(steppedColumns(24, -1, 3, 22), 0);
        QCOMPARE(steppedColumns(2, -1, 3, 22), 3);
        QCOMPARE(steppedColumns(2, 1, 3, 22), 0);

        // Wide and ultra-high-resolution displays (1080p, 4K@1x, 8K@1x) round-trip every
        // column from minColumns to maxColumns in both Days and All Photos.
        struct DisplayCase { double usable; double screen; double dpr; };
        for (const DisplayCase &dc : QList<DisplayCase>{{1600, 1920, 1.0}, {3548, 3840, 1.0}, {7400, 7680, 1.0}}) {
            for (const bool dense : {false, true}) {
                const Metrics m = computeMetrics(dense, dc.usable, dc.screen, dc.dpr, 1.0);
                QVERIFY(m.minColumns >= kMinColumns);
                QVERIFY(m.minColumns < m.maxColumns);
                for (int cols = m.minColumns; cols <= m.maxColumns; ++cols) {
                    const double z = zoomForColumns(dense, cols, dc.usable, dc.screen, dc.dpr);
                    QCOMPARE(computeMetrics(dense, dc.usable, dc.screen, dc.dpr, z).columns, cols);
                }
            }
        }

        // Auto is a step rung even when it isn't on the ladder, and maps back to exactly 1.0,
        // so + then - from Auto returns to Auto and hides Reset (0 means no step: at a limit).
        {
            const QSet<int> ladder{2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 14, 16, 19, 22, 24};
            int offLadder = 0;
            for (double usable = 600; usable <= 7600; usable += 23) {
                for (const bool dense : {false, true}) {
                    const Metrics m = computeMetrics(dense, usable, 7680, 1.0, 1.0);
                    offLadder += ladder.contains(m.columns) ? 0 : 1;
                    QCOMPARE(zoomForColumns(dense, m.columns, usable, 7680, 1.0), 1.0);
                    const int in = steppedColumns(m.columns, +1, m.minColumns, m.maxColumns, m.columns);
                    const int out = steppedColumns(m.columns, -1, m.minColumns, m.maxColumns, m.columns);
                    if (in > 0)
                        QCOMPARE(steppedColumns(in, -1, m.minColumns, m.maxColumns, m.columns), m.columns);
                    if (out > 0)
                        QCOMPARE(steppedColumns(out, +1, m.minColumns, m.maxColumns, m.columns), m.columns);
                }
            }
            QVERIFY2(offLadder > 0, "the sweep must cover an Auto count that is not a ladder rung");
        }

        // The densest count is a ladder rung on every width (#369): between two rungs (17,
        // between 16 and 19) it added a last step that changed the tiles by a few pixels.
        {
            const QSet<int> rungs{2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 14, 16, 19, 22, 24};
            for (double usable = 200; usable <= 7600; usable += 7) {
                for (const bool dense : {false, true}) {
                    const Metrics m = computeMetrics(dense, usable, 7680, 1.0, 1.0);
                    QVERIFY2(rungs.contains(m.maxColumns),
                             qPrintable(QString("max columns %1 at %2 px").arg(m.maxColumns).arg(usable)));
                    QVERIFY(m.columns <= m.maxColumns && m.minColumns <= m.maxColumns);
                    // Stepping out from Auto ends exactly on that rung.
                    int cur = m.columns;
                    while (const int next = steppedColumns(cur, -1, m.minColumns, m.maxColumns, m.columns)) {
                        QVERIFY(next > cur);
                        cur = next;
                    }
                    QCOMPARE(cur, m.maxColumns);
                }
            }
        }

        // Adaptive chrome tiers & gap tighten cleanly as tiles shrink.
        {
            const Metrics large = computeMetrics(false, 1000, 1920, 1.0, zoomForColumns(false, 3, 1000, 1920, 1.0));
            const Metrics compact = computeMetrics(false, 1000, 1920, 1.0, zoomForColumns(false, 11, 1000, 1920, 1.0));
            const Metrics dense = computeMetrics(true, 1000, 1920, 1.0, zoomForColumns(true, 18, 1000, 1920, 1.0));
            QCOMPARE(large.chromeTier, 2);
            QCOMPARE(compact.chromeTier, 1);
            QCOMPARE(dense.chromeTier, 0);
            QVERIFY(dense.tileGap < large.tileGap);
            QVERIFY(dense.tileRadius < large.tileRadius);
            QVERIFY(dense.tileRadius > 0 && large.tileRadius <= 4); // a touch, at every size (#790)
        }

        // Quantized decode buckets stay bounded [96..512] and decode at native sharpness.
        QCOMPARE(decodeBucketForPixels(64), 96);
        QCOMPARE(decodeBucketForPixels(162), 160);
        QCOMPARE(decodeBucketForPixels(170), 208);
        QCOMPARE(decodeBucketForPixels(204), 208);
        QCOMPARE(decodeBucketForPixels(324), 320);
        QCOMPARE(decodeBucketForPixels(960), 512);

        // Exact settled decode size stays bounded [kMinDecodePixels..kMaxDecodePixels] (Q39, #358).
        QCOMPARE(settledDecodePixelsForPixels(-10), kMinDecodePixels);
        QCOMPARE(settledDecodePixelsForPixels(0), kMinDecodePixels);
        QCOMPARE(settledDecodePixelsForPixels(24), kMinDecodePixels);
        QCOMPARE(settledDecodePixelsForPixels(kMinDecodePixels), kMinDecodePixels);
        QCOMPARE(settledDecodePixelsForPixels(48), 48);
        QCOMPARE(settledDecodePixelsForPixels(177), 177);
        QCOMPARE(settledDecodePixelsForPixels(266), 266);
        QCOMPARE(settledDecodePixelsForPixels(354), 354);
        QCOMPARE(settledDecodePixelsForPixels(kMaxDecodePixels), kMaxDecodePixels);
        QCOMPARE(settledDecodePixelsForPixels(513), kMaxDecodePixels);
        QCOMPARE(settledDecodePixelsForPixels(960), kMaxDecodePixels);

        // Issue #358 cases: 1x 1920px @ 1628px usable decodes at exact 177px (not 208px bucket),
        // HiDPI scales via ceil(tileSize * dpr), large 2-col tiles stay capped at 512px,
        // and dense small tiles decode at exact size without rounding up to 96px.
        {
            const Metrics days1x = computeMetrics(false, 1628, 1920, 1.0, 1.0);
            QCOMPARE(days1x.tileSize, 177);
            QCOMPARE(days1x.decodeBucketPx, 208);
            QCOMPARE(days1x.settledDecodePx, 177);
            QCOMPARE(toVariantMap(days1x).value("settledDecodePx").toInt(), 177);

            const Metrics days15x = computeMetrics(false, 1628, 1920, 1.5, 1.0);
            QCOMPARE(days15x.settledDecodePx,
                     settledDecodePixelsForPixels(int(std::ceil(double(days15x.tileSize) * 1.5))));
            QVERIFY(days15x.settledDecodePx < days15x.decodeBucketPx);

            const Metrics days2x = computeMetrics(false, 1628, 1920, 2.0, 1.0);
            QCOMPARE(days2x.settledDecodePx,
                     settledDecodePixelsForPixels(int(std::ceil(double(days2x.tileSize) * 2.0))));
            QVERIFY(days2x.settledDecodePx < days2x.decodeBucketPx);

            const Metrics twoCols = computeMetrics(false, 1600, 1920, 1.0,
                                                   zoomForColumns(false, 2, 1600, 1920, 1.0));
            QCOMPARE(twoCols.columns, 2);
            QVERIFY(twoCols.tileSize > kMaxDecodePixels);
            QCOMPARE(twoCols.decodeBucketPx, kMaxDecodePixels);
            QCOMPARE(twoCols.settledDecodePx, kMaxDecodePixels);

            const Metrics denseSmall = computeMetrics(true, 1200, 1920, 1.0,
                                                      zoomForColumns(true, 24, 1200, 1920, 1.0));
            QVERIFY(denseSmall.tileSize >= kMinDecodePixels && denseSmall.tileSize < 96);
            QCOMPARE(denseSmall.decodeBucketPx, 96);
            QCOMPARE(denseSmall.settledDecodePx, denseSmall.tileSize);
        }

        // Compressed Months & Years card sizing adapts to viewport width and resolution.
        {
            const MonthCardMetrics mSingle = computeMonthCards(320, 1920, 1.0);
            QCOMPARE(mSingle.columns, 1);
            const MonthCardMetrics mNarrow = computeMonthCards(520, 1920, 1.0);
            QCOMPARE(mNarrow.columns, 2);
            const MonthCardMetrics mWide = computeMonthCards(1800, 2560, 1.5);
            QVERIFY(mWide.columns > mNarrow.columns);
            QVERIFY(mWide.cardHeight > 152);
            const MonthCardMetrics mUltra = computeMonthCards(3400, 3440, 1.0);
            QVERIFY(mUltra.columns >= 7 && mUltra.columns <= 8);
            QVERIFY(mUltra.cardHeight <= 300);

            const YearCardMetrics yNarrow = computeYearCards(700);
            const YearCardMetrics yJustBelow = computeYearCards(1039);
            const YearCardMetrics yJustAbove = computeYearCards(1040);
            const YearCardMetrics yWide = computeYearCards(1400);
            const YearCardMetrics yWider = computeYearCards(1800);
            const YearCardMetrics yThree = computeYearCards(2000);
            const YearCardMetrics yFour = computeYearCards(2900);
            QCOMPARE(yNarrow.columns, 1);
            QCOMPARE(yJustBelow.columns, 1);
            QCOMPARE(yJustAbove.columns, 2);
            QVERIFY2(std::abs(yJustBelow.cardHeight - yJustAbove.cardHeight) <= 40,
                     qPrintable(QStringLiteral("%1 vs %2").arg(yJustBelow.cardHeight).arg(yJustAbove.cardHeight)));
            QCOMPARE(yWide.columns, 2);
            QVERIFY(yWide.cardHeight >= 210 && yWide.cardHeight <= 310);
            QCOMPARE(yWider.columns, 2);
            QVERIFY(yWider.cardHeight > 310 && yWider.cardHeight <= 380);
            QCOMPARE(yThree.columns, 3);
            QCOMPARE(yFour.columns, 4);
        }

        // Independent Days / All Photos zoom memory persists across restarts in settings.ini.
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            chitra::Backend::Options opts = backendOptions(dir);
            FakeFilePicker picker;
            {
                chitra::Backend b(opts, &picker);
                QCOMPARE(b.daysTileZoom(), 1.0);
                QCOMPARE(b.allTileZoom(), 1.0);
                b.setDaysTileZoom(1.45);
                b.setAllTileZoom(0.65);
                QVERIFY(std::abs(b.daysTileZoom() - 1.45) < 1e-4);
                QVERIFY(std::abs(b.allTileZoom() - 0.65) < 1e-4);
                // The write happens in the background while the app runs, not only at exit:
                // a later change is saved too.
                const QString ini = QDir(opts.dataDir).filePath(QStringLiteral("settings.ini"));
                const auto saved = [&ini](const char *key) {
                    return QSettings(ini, QSettings::IniFormat).value(QLatin1String(key), -1.0).toDouble();
                };
                QTRY_VERIFY(std::abs(saved("ui/days_tile_zoom") - 1.45) < 1e-4);
                QTRY_VERIFY(std::abs(saved("ui/all_tile_zoom") - 0.65) < 1e-4);
                b.setDaysTileZoom(1.5);
                QTRY_VERIFY(std::abs(saved("ui/days_tile_zoom") - 1.5) < 1e-4);
                b.setDaysTileZoom(1.45);
            }
            {
                chitra::Backend b(opts, &picker);
                QVERIFY(std::abs(b.daysTileZoom() - 1.45) < 1e-4);
                QVERIFY(std::abs(b.allTileZoom() - 0.65) < 1e-4);
                // Resetting Days leaves All Photos untouched.
                b.resetTileZoom(QStringLiteral("days"));
                QCOMPARE(b.daysTileZoom(), 1.0);
                QVERIFY(std::abs(b.allTileZoom() - 0.65) < 1e-4);
                // Invalid values clamp safely.
                b.setAllTileZoom(99.0);
                QCOMPARE(b.allTileZoom(), kMaxTileZoom);
                b.setAllTileZoom(-5.0);
                QCOMPARE(b.allTileZoom(), 1.0);
            }
        }
    }
};

CHITRA_TEST_CLASS(BrowsingTests)

#include "chitra_tests_browsing.moc"
