// Core tests: export. Run with `chitra_tests ExportTests [testFunction...]`.
#include "chitra_test_support.h"
#include "infopanel.h"

class ExportTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    // #523: an edited photo, an original and a Shared Album's photo are cached under checksums
    // that the viewer, export and drag-out get from the grid's snapshot.
    void singlePhotoActionsGetChecksumsFromTheGrid() {
        using chitra::CacheTier;
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("cache")) && QDir().mkpath(dir.filePath("out")));
        const auto jpeg = [](QRgb color, const QSize &size) {
            QImage img(size, QImage::Format_RGB32);
            img.fill(color);
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            img.save(&buffer, "JPG");
            return bytes;
        };
        const QByteArray edit = jpeg(0xffd02040, {60, 40}), camera = jpeg(0xff2040d0, {90, 30}),
                         shared = jpeg(0xff20d040, {50, 70});
        const QString dbPath = dir.filePath("data/catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            const auto photo = [](const char *source, const char *id, const char *name, const char *original) {
                chitra::LightAsset a = lightAsset(id, 20261209, 1765000000000LL);
                a.sourceId = source;
                a.filename = name;
                a.originalChecksum = original;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {photo("icloud", "edited", "IMG_E.JPG", "orig_e")}));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {photo("icloud_shared", "theirs", "IMG_S.JPG", "orig_s")}));
            QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_cs' WHERE asset_id = 'edited';"
                                    "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES ('icloud_shared', 'S', '', 'shared', 'S');"
                                    "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud_shared', 'S', 'theirs');"));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("edit_cs", CacheTier::Display, "jpg", edit).isEmpty());
            QVERIFY(!cache.storeBytes("orig_e", CacheTier::Original, "JPG", camera).isEmpty());
            QVERIFY(!cache.storeBytes("orig_s", CacheTier::Original, "JPG", shared).isEmpty());
        }
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QList<QList<QUrl>> dragged;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &) { dragged.push_back(urls); });
        const auto check = [&](const QString &key, const QSize &shown, const QString &name, const QByteArray &exported,
                               const QString &dragName, const QByteArray &drag) {
            QTRY_COMPARE(backend.rowModel()->compositeKeyAt(0), key);
            backend.openViewer(0);
            QTRY_COMPARE(QSize(backend.viewerContentWidth(), backend.viewerContentHeight()), shown);
            QTRY_COMPARE(backend.info()->details().value("key").toString(), key);
            backend.closeViewer();
            picker.nextSavePath = dir.filePath("out/" + name);
            backend.setFocusedIndex(0);
            backend.exportCurrentOrSelected();
            QTRY_COMPARE(readFile(dir.filePath("out/" + name)), exported);
            const int before = dragged.size();
            backend.beginDragOut(0);
            QTRY_COMPARE(dragged.size(), before + 1);
            const QString path = dragged.last().value(0).toLocalFile();
            QCOMPARE(QFileInfo(path).fileName(), dragName);
            QCOMPARE(readFile(path), drag);
        };
        check("icloud|edited", QSize(60, 40), "IMG_E.JPG", camera, "IMG_E.jpg", edit);
        backend.openAlbum("icloud_shared", "S");
        check("icloud_shared|theirs", QSize(50, 70), "IMG_S.JPG", shared, "IMG_S.JPG", shared);
    }

    // #2: a drag of a large selection that would need too many downloads is refused at once.
    void dragRefusesASelectionThatNeedsTooManyDownloads() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"),
                                  syncRows("d", QDate(2025, 3, 16), 4, 15))); // 60, none cached
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 60);
        backend.selectAll();
        backend.beginDragOut(10);
        QTRY_COMPARE(backend.dragOutCount(), 0);
        QVERIFY(backend.noticeMessage().contains("Too many of these photos still need downloading"));
        // Fifty is still allowed.
        backend.clearNotice();
        for (int i = 50; i < 60; ++i)
            backend.toggleSelected(i);
        QCOMPARE(backend.selectedCount(), 50);
        backend.beginDragOut(10);
        QTRY_VERIFY(!backend.errorMessage().isEmpty()); // offline, not refused as too many
        QVERIFY(!backend.noticeMessage().contains("Too many"));
    }

    // #183: the portal is told which window to open its dialog over. On X11 that is the
    // window's id in hex; Wayland would need an xdg-foreign handle (see portalParentWindow).
    void portalParentWindowNamesTheX11Window() {
        QCOMPARE(chitra::portalParentWindow("xcb", 0x3a00007), QString("x11:3a00007"));
        QCOMPARE(chitra::portalParentWindow("xcb", 0), QString());
        QCOMPARE(chitra::portalParentWindow("wayland", 42), QString());
        QCOMPARE(chitra::portalParentWindow("offscreen", 42), QString());
    }

    // #183: against a stand-in portal. With no portal, or a portal without a file chooser
    // backend, the picker says what to install; it then cancels and picks normally once one
    // is there, without restarting the app.
    void portalPickerExplainsAMissingPortalAndRecovers() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QTemporaryDir dir;
        chitra::PortalFilePicker picker(QDBusConnection::sessionBus(), service);
        QSignalSpy failed(&picker, &chitra::FilePicker::failed);
        QSignalSpy cancelled(&picker, &chitra::FilePicker::cancelled);
        QSignalSpy saved(&picker, &chitra::FilePicker::savePathPicked);
        const auto explainsTheFix = [](const QString &message) {
            return message.contains("xdg-desktop-portal ") && message.contains("xdg-desktop-portal-gtk")
                && !message.contains("org.freedesktop");
        };

        picker.pickDirectory("Choose Export Folder");
        QTRY_COMPARE(failed.size(), 1);
        QVERIFY2(explainsTheFix(failed.at(0).at(0).toString()), qPrintable(failed.at(0).at(0).toString()));

        FakePortal portal(service);
        portal.fileChooser = false;
        QVERIFY(portal.start());
        picker.saveFile("Export Original", "a.jpg");
        QTRY_COMPARE(failed.size(), 2);
        QVERIFY2(explainsTheFix(failed.at(1).at(0).toString()), qPrintable(failed.at(1).at(0).toString()));

        // A backend is installed; the user tries again.
        portal.fileChooser = true;
        portal.response = 1;
        picker.saveFile("Export Original", "a.jpg");
        QTRY_COMPARE(cancelled.size(), 1);
        portal.response = 0;
        portal.uris = {QUrl::fromLocalFile(dir.filePath("a.jpg")).toString()};
        picker.saveFile("Export Original", "a.jpg");
        QTRY_COMPARE(saved.size(), 1);
        QCOMPARE(saved.at(0).at(0).toString(), dir.filePath("a.jpg"));
        QCOMPARE(failed.size(), 2);
        QCOMPARE(cancelled.size(), 1);

        QCOMPARE(portal.calls.size(), 2);
        const QDBusMessage &call = portal.calls.last();
        QCOMPARE(call.member(), QString("SaveFile"));
        QCOMPARE(call.arguments().value(1).toString(), QString("Export Original"));
        QCOMPARE(portal.options(1).value("current_name").toString(), QString("a.jpg"));
        QCOMPARE(portal.options(1).value("modal").toBool(), true);
    }

    // #183, export's side: no portal leaves the selection unexported with the fix named, and
    // exporting again once a portal is there writes the files.
    void exportWithoutAPortalSaysWhatToInstallAndWorksOnRetry() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos") && QDir(dir.path()).mkpath("exports"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")) && db.open());
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (const char *id : {"red", "blue"}) {
                chitra::LightAsset a = lightAsset(id, 20261209, 1765000000000LL);
                a.filename = QStringLiteral("%1.png").arg(id);
                files.insert(a.assetId, dir.filePath("photos/" + a.filename));
                QVERIFY(writeTestImage(files.value(a.assetId), id == QLatin1String("red") ? Qt::red : Qt::blue));
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), assets, files));
        }
        FakePortal portal(service);
        chitra::PortalFilePicker picker(QDBusConnection::sessionBus(), service);
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 2);
        backend.toggleSelected(0);
        backend.toggleSelected(1);

        backend.exportCurrentOrSelected();
        QTRY_VERIFY2(backend.errorMessage().contains("xdg-desktop-portal"), qPrintable(backend.errorMessage()));
        QVERIFY(QDir(dir.filePath("exports")).isEmpty());

        QVERIFY(portal.start());
        portal.uris = {QUrl::fromLocalFile(dir.filePath("exports")).toString()};
        backend.exportCurrentOrSelected();
        QTRY_COMPARE(QDir(dir.filePath("exports")).entryList(QDir::Files),
                     QStringList({"blue.png", "red.png"}));
        QCOMPARE(portal.calls.size(), 1);
        QCOMPARE(portal.calls.first().member(), QString("OpenFile"));
        QCOMPARE(portal.options(0).value("directory").toBool(), true);
    }

    // The viewer's Export is for the photo on screen: a selection left in the grid behind it
    // (a double-click while selecting keeps it) must not go out in its place.
    void viewerExportTakesThePhotoOnScreenNotTheSelection() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos") && QDir(dir.path()).mkpath("exports"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")) && db.open());
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            qint64 taken = 1765000000000LL;
            for (const char *id : {"red", "green", "blue"}) {
                chitra::LightAsset a = lightAsset(id, 20261209, taken--); // newest first: red, green, blue
                a.filename = QStringLiteral("%1.png").arg(id);
                files.insert(a.assetId, dir.filePath("photos/" + a.filename));
                QVERIFY(writeTestImage(files.value(a.assetId), QColor(id)));
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), assets, files));
        }
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 3);

        backend.toggleSelected(0);
        backend.toggleSelected(1);
        backend.openViewer(2);
        QVERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QString("blue"));
        QCOMPARE(backend.selectedCount(), 2);

        picker.nextSavePath = dir.filePath("exports/out.png");
        picker.nextDirectory = dir.filePath("exports"); // where a batch would go
        backend.exportCurrentOrSelected();
        QCOMPARE(picker.saveRequests, 1);
        QCOMPARE(picker.directoryRequests, 0);
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("exports/out.png")));
        QCOMPARE(QImage(dir.filePath("exports/out.png")).pixelColor(4, 4), QColor("blue"));
        QCOMPARE(QDir(dir.filePath("exports")).entryList(QDir::Files), QStringList{"out.png"});

        // Back in the grid, Export is the selection's again.
        backend.closeViewer();
        backend.exportCurrentOrSelected();
        QCOMPARE(picker.directoryRequests, 1);
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("exports/red.png"))
                    && QFileInfo::exists(dir.filePath("exports/green.png")));
    }

    void backendBatchExportHandlesDuplicateFilenames() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos/sub1"));
        QVERIFY(QDir(dir.path()).mkpath("photos/sub2"));
        QVERIFY(QDir(dir.path()).mkpath("exports"));
        QVERIFY(writeTestImage(dir.filePath("photos/sub1/IMG_0001.png"), Qt::red, 32, 24));
        QVERIFY(writeTestImage(dir.filePath("photos/sub2/IMG_0001.png"), Qt::blue, 32, 24));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")) && db.open());
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (const char *sub : {"sub1", "sub2"}) {
                chitra::LightAsset a = lightAsset(sub, 20261209, 1765000000000LL);
                a.filename = QStringLiteral("IMG%1%3.png"); // no place markers
                files.insert(a.assetId, dir.filePath(QStringLiteral("photos/%1/IMG_0001.png").arg(sub)));
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), assets, files));
        }

        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 2);

        backend.toggleSelected(0);
        backend.toggleSelected(1);
        picker.nextDirectory = dir.filePath("exports");
        backend.exportCurrentOrSelected();

        QTRY_VERIFY(QFileInfo::exists(dir.filePath("exports/IMG%1%3.png"))
                    && QFileInfo::exists(dir.filePath("exports/IMG%1%3_1.png")));
        QTRY_COMPARE(QDir(dir.filePath("exports")).entryList(QDir::Files).size(), 2);
        const QStringList exported = QDir(dir.filePath("exports")).entryList(QDir::Files);
        QVERIFY(exported.contains("IMG%1%3.png"));
        QVERIFY(exported.contains("IMG%1%3_1.png"));
    }

    void backendSanitizesPathTraversalExportFilenames() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        QVERIFY(QDir(dir.path()).mkpath("cache"));
        const QString destDir = dir.filePath("exports/nested/dest");
        QVERIFY(QDir().mkpath(destDir));

        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo src;
            src.sourceId = QStringLiteral("icloud");
            src.kind = QStringLiteral("icloud");
            src.label = QStringLiteral("iCloud Photos");
            QVERIFY(db.upsertSource(src));

            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("chk_evil", chitra::CacheTier::Original, "jpg", QByteArray("evil-bytes")).isEmpty());
            QVERIFY(!cache.storeBytes("chk_dotdot", chitra::CacheTier::Original, "jpg", QByteArray("dotdot-bytes")).isEmpty());

            chitra::LightAsset a1;
            a1.sourceId = QStringLiteral("icloud");
            a1.assetId = QStringLiteral("asset-evil");
            a1.filename = QStringLiteral("../../evil.jpg");
            a1.originalChecksum = QStringLiteral("chk_evil");
            a1.captureEpochMs = 1700000002000LL;
            a1.localDay = 20261209;

            chitra::LightAsset a2;
            a2.sourceId = QStringLiteral("icloud");
            a2.assetId = QStringLiteral("asset-dotdot");
            a2.filename = QStringLiteral("..");
            a2.originalChecksum = QStringLiteral("chk_dotdot");
            a2.captureEpochMs = 1700000001000LL;
            a2.localDay = 20261209;

            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), {a1, a2}));
        }

        FakeFilePicker picker;
        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath("data");
        opts.cacheDir = dir.filePath("cache");
        opts.sessionDir = dir.filePath("sess");
        opts.autoStartICloud = false;

        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 2);

        backend.toggleSelected(0);
        backend.toggleSelected(1);
        picker.nextDirectory = destDir;
        backend.exportCurrentOrSelected();

        QTRY_VERIFY(QFileInfo::exists(QDir(destDir).filePath("evil.jpg"))
                    && QFileInfo::exists(QDir(destDir).filePath("asset-dotdot.jpg")));
        QTRY_COMPARE(QDir(destDir).entryList(QDir::Files).size(), 2);
        QVERIFY(!QFileInfo::exists(dir.filePath("exports/evil.jpg")));
        QVERIFY(!QFileInfo::exists(dir.filePath("exports/nested/evil.jpg")));
    }

    // #2: what each kind of photo becomes when dragged out, and what is downloaded when missing.
    void dragOutPicksFormatsAndNames() {
        using chitra::CacheTier;
        using chitra::dragout::resolveSource;
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"));
        const auto cloud = [](const char *id, const char *name, quint8 flags = chitra::FlagNone) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = id;
            a.filename = name;
            a.flags = flags;
            return a;
        };

        // HEIC: the display JPEG under the photo's own name, even when the HEIC is cached.
        chitra::LightAsset heic = cloud("heic", "IMG_0001.HEIC");
        const QString heicDisplay = cache.storeBytes(heic.compositeKey(), CacheTier::Display, "jpg", "display");
        QVERIFY(!heicDisplay.isEmpty());
        heic.originalChecksum = "orig_heic";
        QVERIFY(!cache.storeBytes("orig_heic", CacheTier::Original, "HEIC", "heic").isEmpty());
        chitra::dragout::Source s = resolveSource(heic, cache);
        QCOMPARE(s.path, heicDisplay);
        QCOMPARE(s.fileName, QString("IMG_0001.jpg"));

        s = resolveSource(cloud("heic2", "IMG_0002.HEIC"), cache);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Display);
        QCOMPARE(s.fileName, QString("IMG_0002.jpg"));

        // Unedited JPEG: the original bytes, downloaded as an original when missing.
        chitra::LightAsset jpg = cloud("jpg", "IMG_0003.JPG");
        jpg.originalChecksum = "orig_jpg";
        s = resolveSource(jpg, cache);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Original);
        QCOMPARE(s.fileName, QString("IMG_0003.JPG"));
        const QString jpgOriginal = cache.storeBytes("orig_jpg", CacheTier::Original, "JPG", "jpeg");
        QCOMPARE(resolveSource(jpg, cache).path, jpgOriginal);

        // Edited JPEG: the display rendition, which carries the edit.
        chitra::LightAsset edited = cloud("edited", "IMG_0004.JPG", chitra::FlagEdited);
        edited.originalChecksum = "orig_jpg";
        edited.editedChecksum = "edit_cs";
        const QString editedDisplay = cache.storeBytes("edit_cs", CacheTier::Display, "jpg", "edited");
        s = resolveSource(edited, cache);
        QCOMPARE(s.path, editedDisplay);
        QCOMPARE(s.fileName, QString("IMG_0004.jpg"));

        // Live Photo: the still.
        s = resolveSource(cloud("live", "IMG_0005.HEIC", chitra::FlagLivePhoto), cache);
        QCOMPARE(s.fetchTier, CacheTier::Display);
        QCOMPARE(s.fileName, QString("IMG_0005.jpg"));

        // Video: the original when cached, else the playback copy, else download the playback copy.
        chitra::LightAsset video = cloud("vid", "CLIP.MOV", chitra::FlagVideo);
        s = resolveSource(video, cache);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Video);
        QCOMPARE(s.fileName, QString("CLIP.MOV"));
        const QString playback = cache.storeBytes(video.compositeKey(), CacheTier::Video, "mp4", "playback");
        s = resolveSource(video, cache);
        QCOMPARE(s.path, playback);
        QCOMPARE(s.fileName, QString("CLIP.mp4"));
        video.originalChecksum = "orig_vid";
        const QString videoOriginal = cache.storeBytes("orig_vid", CacheTier::Original, "MOV", "original");
        s = resolveSource(video, cache);
        QCOMPARE(s.path, videoOriginal);
        QCOMPARE(s.fileName, QString("CLIP.MOV"));

        // A catalog filename never names a path outside the staging folder.
        QCOMPARE(resolveSource(cloud("evil", "../../etc/IMG.HEIC"), cache).fileName, QString("IMG.jpg"));
    }

    // #283: drag.format decides which file a photo hands over; a video is the same in every
    // format. Checked on the bytes and the real format of the staged file, for an edited
    // photo (whose original differs from what it shows), an unedited JPEG, a HEIC and a video.
    void dragOutFormatSettingHandsOverTheChosenFile() {
        using chitra::CacheTier;
        const auto jpegBytes = [](QRgb color, int size) {
            QImage img(size, size, QImage::Format_RGB32);
            img.fill(color);
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            img.save(&buffer, "JPG");
            return bytes;
        };
        const QByteArray editedDisplay = jpegBytes(0xffd02040, 40); // what the photo shows, with the edit
        const QByteArray editedOriginal = jpegBytes(0xff2040d0, 48); // what the camera made
        const QByteArray plainDisplay = jpegBytes(0xff20d040, 32);
        const QByteArray plainOriginal = jpegBytes(0xff20d040, 64);
        const QByteArray heicDisplay = jpegBytes(0xffd0d020, 36);
        const QByteArray heicOriginal = QByteArray::fromHex("0000001866747970686569630000000068656963") + "pixels";
        const QByteArray videoOriginal = QByteArray::fromHex("0000001466747970717420200000000071742020") + "frames";
        QVERIFY(editedDisplay != editedOriginal && plainDisplay != plainOriginal);

        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            const char *rows[][3] = {{"edited", "IMG_E.JPG", "orig_e"}, {"plain", "IMG_P.JPG", "orig_p"},
                                     {"heic", "IMG_H.HEIC", "orig_h"}, {"video", "CLIP.MOV", "orig_v"},
                                     {"odd", "IMG_O.HEIC", "orig_o"}};
            qint64 capture = 1760000040000LL;
            for (const auto &row : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = row[0];
                a.filename = row[1];
                a.originalChecksum = row[2];
                a.captureEpochMs = capture -= 1000;
                a.localDay = 20251009;
                if (a.assetId == "video")
                    a.flags = chitra::FlagVideo;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            QVERIFY(execSql(dir.filePath("data/catalog.db"),
                            "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_cs' WHERE asset_id = 'edited';"));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("edit_cs", CacheTier::Display, "jpg", editedDisplay).isEmpty());
            QVERIFY(!cache.storeBytes("orig_e", CacheTier::Original, "JPG", editedOriginal).isEmpty());
            QVERIFY(!cache.storeBytes("icloud|plain", CacheTier::Display, "jpg", plainDisplay).isEmpty());
            QVERIFY(!cache.storeBytes("orig_p", CacheTier::Original, "JPG", plainOriginal).isEmpty());
            QVERIFY(!cache.storeBytes("icloud|heic", CacheTier::Display, "jpg", heicDisplay).isEmpty());
            QVERIFY(!cache.storeBytes("orig_h", CacheTier::Original, "HEIC", heicOriginal).isEmpty());
            QVERIFY(!cache.storeBytes("orig_v", CacheTier::Original, "MOV", videoOriginal).isEmpty());
            // iCloud sometimes serves the HEIC itself as the display rendition.
            QVERIFY(!cache.storeBytes("icloud|odd", CacheTier::Display, "jpg", heicOriginal).isEmpty());
        }

        chitra::Backend::Options opts = backendOptions(dir);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 5);
        QList<QList<QUrl>> launched;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &) { launched.push_back(urls); });

        struct Handed {
            QString name;
            QByteArray bytes;
            QString format; // sniffed from the file itself
        };
        const auto drag = [&](int index) {
            const int before = launched.size();
            backend.beginDragOut(index);
            if (!QTest::qWaitFor([&] { return launched.size() > before; }, 5000))
                return Handed{};
            const QString path = launched.last().value(0).toLocalFile();
            // Only a staged copy counts, never the cache's own file.
            if (!path.startsWith(backend.dragStagingRoot() + "/"))
                return Handed{};
            return Handed{QFileInfo(path).fileName(), readFile(path), chitra::dragout::sniffImageSuffix(path)};
        };
        const auto check = [&](const QString &what, int index, const QString &name, const QByteArray &bytes,
                               const QString &format) {
            const Handed h = drag(index);
            QVERIFY2(!h.name.isEmpty(), qPrintable(what + ": no staged drag"));
            QCOMPARE(h.name, name);
            QVERIFY2(h.bytes == bytes, qPrintable(what + ": handed over other bytes"));
            QCOMPARE(h.format, format);
        };
        const auto formatInForce = [&] {
            for (const QVariant &entry : backend.settings())
                if (entry.toMap().value("id") == "drag.format")
                    return entry.toMap().value("value");
            return QVariant();
        };
        const auto setFormat = [&](const char *value) {
            backend.setSetting("drag.format", value);
            QTRY_COMPARE(formatInForce(), QVariant(value));
        };
        const auto expectAll = [&](const char *format, const QByteArray &edited, const QString &editedName,
                                   const QByteArray &plain, const QString &plainName, const QByteArray &heic,
                                   const QString &heicName, const QString &heicFormat) {
            const QString f = QString::fromLatin1(format);
            check(f + " edited", 0, editedName, edited, "jpg");
            check(f + " unedited", 1, plainName, plain, "jpg");
            check(f + " heic", 2, heicName, heic, heicFormat);
            // A video never changes; its extension is not the oracle, its bytes are.
            const Handed v = drag(3);
            QCOMPARE(v.name, QString("CLIP.MOV"));
            QVERIFY2(v.bytes == videoOriginal, qPrintable(f + " video"));
            // The display rendition is handed over as it is, never relabeled as a JPEG: here
            // iCloud supplied a HEIC, so the file keeps what it is.
            if (QString(format) != "original")
                check(f + " heic rendition", 4, "IMG_O.heic", heicOriginal, "heic");
        };

        // Default: today's behavior.
        QCOMPARE(formatInForce(), QVariant("auto"));
        expectAll("auto", editedDisplay, "IMG_E.jpg", plainOriginal, "IMG_P.JPG", heicDisplay, "IMG_H.jpg", "jpg");

        setFormat("jpeg"); // every photo as iCloud's display JPEG
        expectAll("jpeg", editedDisplay, "IMG_E.jpg", plainDisplay, "IMG_P.jpg", heicDisplay, "IMG_H.jpg", "jpg");

        setFormat("original"); // the camera's files: the edit is not in them
        expectAll("original", editedOriginal, "IMG_E.JPG", plainOriginal, "IMG_P.JPG", heicOriginal, "IMG_H.HEIC", "heic");

        // A value the setting doesn't have is refused and changes nothing.
        backend.setSetting("drag.format", "png");
        QCOMPARE(formatInForce(), QVariant("original"));
        backend.setSetting("drag.format", QVariant()); // reset: back to today's behavior
        QTRY_COMPARE(formatInForce(), QVariant("auto"));
        check("reset", 0, "IMG_E.jpg", editedDisplay, "jpg");
    }

    // #283: an original that isn't cached is fetched as an original, never as the display JPEG.
    void dragOutFormatPicksWhatToDownload() {
        using chitra::CacheTier;
        using chitra::dragout::Format;
        using chitra::dragout::resolveSource;
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"));
        chitra::LightAsset heic;
        heic.sourceId = "icloud";
        heic.assetId = "heic";
        heic.filename = "IMG_1.HEIC";
        heic.originalChecksum = "orig";

        auto s = resolveSource(heic, cache, Format::Original);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Original);
        QCOMPARE(s.fileName, QString("IMG_1.HEIC"));
        s = resolveSource(heic, cache, Format::Jpeg);
        QCOMPARE(s.fetchTier, CacheTier::Display);
        QCOMPARE(s.fileName, QString("IMG_1.jpg"));
        QCOMPARE(resolveSource(heic, cache).fetchTier, CacheTier::Display); // Auto

        chitra::LightAsset video = heic;
        video.assetId = "vid";
        video.filename = "CLIP.MOV";
        video.flags = chitra::FlagVideo;
        for (const Format format : {Format::Auto, Format::Jpeg, Format::Original}) {
            s = resolveSource(video, cache, format);
            QCOMPARE(s.fetchTier, CacheTier::Video);
            QCOMPARE(s.fileName, QString("CLIP.MOV"));
        }
        QCOMPARE(chitra::dragout::formatFromSetting("jpeg"), Format::Jpeg);
        QCOMPARE(chitra::dragout::formatFromSetting("original"), Format::Original);
        QCOMPARE(chitra::dragout::formatFromSetting("auto"), Format::Auto);
        QCOMPARE(chitra::dragout::formatFromSetting(""), Format::Auto);
    }

    void dragOutStagingNamesFilesAndPreview() {
        using namespace chitra::dragout;
        QTemporaryDir dir;

        QSet<QString> claimed;
        QCOMPARE(uniqueName("IMG_1.jpg", claimed), QString("IMG_1.jpg"));
        QCOMPARE(uniqueName("IMG_1.jpg", claimed), QString("IMG_1_1.jpg"));
        QCOMPARE(uniqueName("IMG_1.jpg", claimed), QString("IMG_1_2.jpg"));
        QCOMPARE(uniqueName("IMG%1%3.jpg", claimed), QString("IMG%1%3.jpg"));
        QCOMPARE(uniqueName("IMG%1%3.jpg", claimed), QString("IMG%1%3_1.jpg"));

        // iCloud sometimes serves the HEIC itself as the display rendition.
        const QString servedHeic = dir.filePath("served.jpg");
        QVERIFY(write(servedHeic, QByteArray("\0\0\0\x18" "ftypheic", 12) + QByteArray(32, 'x')));
        QCOMPARE(nameMatchingContent("IMG_7.jpg", servedHeic), QString("IMG_7.heic"));
        const QString realJpeg = dir.filePath("real.jpg");
        QVERIFY(writeTestImage(realJpeg, Qt::red, 64, 48));
        QCOMPARE(nameMatchingContent("IMG_8.JPEG", realJpeg), QString("IMG_8.JPEG"));
        const QString unknown = dir.filePath("unknown.bin");
        QVERIFY(write(unknown, "not an image"));
        QCOMPARE(nameMatchingContent("IMG_9.jpg", unknown), QString("IMG_9.jpg"));

        // Staged files have the cached bytes; removing one leaves the cache alone.
        QVERIFY(QDir().mkpath(dir.filePath("stage")));
        const QString cached = dir.filePath("cached.bin");
        QVERIFY(write(cached, "cached-bytes"));
        const QString staged = dir.filePath("stage/IMG_1.jpg");
        QString err;
        QVERIFY2(placeFile(cached, staged, &err), qPrintable(err));
        QCOMPARE(readFile(staged), QByteArray("cached-bytes"));
        QVERIFY(!placeFile(cached, staged, &err));
        QVERIFY(QFile::remove(staged));
        QCOMPARE(readFile(cached), QByteArray("cached-bytes"));

        // Fresh batches survive the sweep on each drag; the sweep at startup removes all.
        const QString root = dir.filePath("drag");
        QVERIFY(QDir().mkpath(root + "/1-1"));
        QVERIFY(write(root + "/1-1/a.jpg", "x"));
        QCOMPARE(pruneStaging(root, 3600), 0);
        QVERIFY(QFileInfo::exists(root + "/1-1/a.jpg"));
        QCOMPARE(pruneStaging(root, 0), 1);
        QVERIFY(!QFileInfo::exists(root + "/1-1"));

        // Preview: the thumbnail, with a count badge in the accent colour only for several.
        const QColor accent("#22aa44");
        const auto accentPixels = [&](const QImage &img) {
            int n = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x)
                    n += img.pixelColor(x, y) == accent ? 1 : 0;
            return n;
        };
        const QImage single = composePreview(realJpeg, 1, accent, Qt::white, 2.0);
        QVERIFY(!single.isNull());
        QCOMPARE(single.devicePixelRatio(), 2.0);
        const QColor middle = single.pixelColor(single.width() / 2, single.height() / 2);
        QVERIFY2(middle.red() > 200 && middle.green() < 60 && middle.blue() < 60, qPrintable(middle.name()));
        QCOMPARE(accentPixels(single), 0);
        QVERIFY(accentPixels(composePreview(realJpeg, 3, accent, Qt::white, 2.0)) > 100);
        QVERIFY(!composePreview(QString(), 2, accent, Qt::white, 1.0).isNull());
    }

    // #155: an app that edits a dropped file in place must not change the cached original. A btrfs
    // reflink hides a shared inode, so this runs on tmpfs, which can hard-link but not reflink.
    void placedFileNeverSharesBytesWithCache() {
        using namespace chitra::dragout;
        QTemporaryDir dir(QStringLiteral("/dev/shm/chitra-test-XXXXXX"));
        if (!dir.isValid())
            QSKIP("needs a writable /dev/shm");
        const QString cached = dir.filePath("cached.bin");
        const QByteArray original(1024 * 1024, 'x');
        QVERIFY(write(cached, original));
        QVERIFY(QDir().mkpath(dir.filePath("stage")));
        const QString staged = dir.filePath("stage/IMG_1.jpg");
        QString err;

        QVERIFY2(placeFile(cached, staged, &err), qPrintable(err));
        struct stat st{};
        QCOMPARE(::stat(QFile::encodeName(staged).constData(), &st), 0);
        QCOMPARE(st.st_nlink, nlink_t(1));
        QCOMPARE(readFile(staged), original);
        QFile edit(staged);
        QVERIFY(edit.open(QIODevice::ReadWrite));
        QCOMPARE(edit.write("edited"), qint64(6));
        edit.close();
        QVERIFY(readFile(staged).startsWith("edited"));
        QCOMPARE(readFile(cached), original);

        // A copy that runs out of room (here: past the file size limit) leaves nothing behind.
        rlimit before{};
        QCOMPARE(getrlimit(RLIMIT_FSIZE, &before), 0);
        const auto oldHandler = std::signal(SIGXFSZ, SIG_IGN);
        const rlimit small{64 * 1024, before.rlim_max};
        QCOMPARE(setrlimit(RLIMIT_FSIZE, &small), 0);
        const bool placedTruncated = placeFile(cached, dir.filePath("stage/IMG_2.jpg"), &err);
        setrlimit(RLIMIT_FSIZE, &before);
        std::signal(SIGXFSZ, oldHandler);
        QVERIFY(!placedTruncated);
        QVERIFY(!err.isEmpty());
        QCOMPARE(QDir(dir.filePath("stage")).entryList(QDir::Files | QDir::Hidden), QStringList{"IMG_1.jpg"});
    }

    // #2: with iCloud sync offline, dragging an uncached photo says so instead of doing nothing.
    void backendDragOutOfflineSaysWhy() {
        QTemporaryDir dir;
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "a";
            a.filename = "IMG_0001.HEIC";
            a.captureEpochMs = 1760000010000LL;
            a.localDay = 20251009;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a}));
        }
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QCOMPARE(backend.totalCount(), 1);
        int launches = 0;
        backend.setDragLauncher([&](const QList<QUrl> &, const QImage &) { ++launches; });
        backend.beginDragOut(0);
        QTRY_COMPARE(backend.errorMessage(), QString("This photo isn’t downloaded, and iCloud can’t be reached."));
        QVERIFY(!backend.dragOutPreparing());
        backend.endDragGesture();
        QCOMPARE(launches, 0);
    }

    // Ctrl+C on a video puts the video file on the clipboard, not its poster frame,
    // downloading it first if needed.
    void backendCopyVideoPutsFileOnClipboard() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            const char *rows[][2] = {{"cached", "IMG_0001.MOV"}, {"remote", "IMG_0002.MOV"}};
            qint64 capture = 1760000010000LL;
            for (const auto &row : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = row[0];
                a.filename = row[1];
                a.flags = chitra::FlagVideo;
                a.captureEpochMs = capture--;
                a.localDay = 20251009;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("icloud|cached", chitra::CacheTier::Video, "mp4", "video-cached").isEmpty());
            // Both have a poster frame cached, which must not be what gets copied.
            QVERIFY(!cache.storeBytes("icloud|cached", chitra::CacheTier::Display, "jpg", "poster").isEmpty());
            QVERIFY(!cache.storeBytes("icloud|remote", chitra::CacheTier::Display, "jpg", "poster").isEmpty());
        }

        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'video':\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            rel = 'video/dd/ee/' + aid + '.mp4'\n"
            "            p = cache_dir / rel\n"
            "            p.parent.mkdir(parents=True, exist_ok=True)\n"
            "            p.write_bytes(('video-' + aid).encode())\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'video', 'cache_key': 'icloud|' + aid, 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 2);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        const auto copied = [] {
            const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
            if (!mime || mime->hasImage() || mime->urls().size() != 1)
                return QString();
            const QString path = mime->urls().first().toLocalFile();
            return QFileInfo(path).fileName() + "=" + QString::fromUtf8(readFile(path));
        };

        QGuiApplication::clipboard()->clear();
        backend.copyAssetToClipboard(0);
        QTRY_COMPARE(copied(), QString("IMG_0001.mp4=video-cached"));

        backend.copyAssetToClipboard(1);
        QTRY_COMPARE(copied(), QString("IMG_0002.mp4=video-remote"));
    }

    // #2 with a fake sidecar: a selection drag waits for its missing photo and goes out in grid
    // order under real, unique names; releasing early or a failed download never starts a drag.
    void backendDragOutDownloadsStagesAndRecovers() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            const char *rows[][2] = {{"a", "IMG_0001.HEIC"}, {"b", "IMG_0002.HEIC"}, {"c", "IMG_0001.HEIC"},
                                     {"slow", "IMG_0004.HEIC"}, {"bad", "IMG_0005.HEIC"}};
            qint64 capture = 1760000010000LL;
            for (const auto &row : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = row[0];
                a.filename = row[1];
                a.captureEpochMs = capture--;
                a.localDay = 20251009;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("icloud|a", chitra::CacheTier::Display, "jpg", "display-a").isEmpty());
            QVERIFY(!cache.storeBytes("icloud|c", chitra::CacheTier::Display, "jpg", "display-c").isEmpty());
        }

        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys, time\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'display':\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            if aid == 'bad':\n"
            "                emit({'event': 'asset_failed', 'asset_id': aid, 'tier': 'display', 'reason': 'CDN said no'})\n"
            "                continue\n"
            "            if aid == 'slow':\n"
            "                time.sleep(1.0)\n"
            "            rel = 'display/dd/ee/' + aid + '.jpg'\n"
            "            p = cache_dir / rel\n"
            "            p.parent.mkdir(parents=True, exist_ok=True)\n"
            "            p.write_bytes(('display-' + aid).encode())\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'display', 'cache_key': 'icloud|' + aid, 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 5);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        QList<QList<QUrl>> launched;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &preview) {
            QVERIFY(!preview.isNull());
            launched.push_back(urls);
        });
        const auto stagedFiles = [&](int drag) {
            QStringList out;
            for (const QUrl &url : launched.at(drag)) {
                const QString path = url.toLocalFile();
                if (!path.startsWith(backend.dragStagingRoot() + "/"))
                    out << QStringLiteral("unstaged:") + path;
                else
                    out << QFileInfo(path).fileName() + "=" + QString::fromUtf8(readFile(path));
            }
            return out;
        };

        // Pressing a selected tile drags the whole selection, once "b" has downloaded.
        backend.toggleSelected(0);
        backend.toggleSelected(1);
        backend.toggleSelected(2);
        backend.beginDragOut(1);
        QVERIFY(backend.dragOutPreparing());
        QCOMPARE(backend.dragOutCount(), 3);
        QTRY_COMPARE(launched.size(), 1);
        QVERIFY(!backend.dragOutPreparing());
        QCOMPARE(stagedFiles(0), QStringList({"IMG_0001.jpg=display-a", "IMG_0002.jpg=display-b",
                                              "IMG_0001_1.jpg=display-c"}));
        backend.endDragGesture(); // the release after the system drag ends changes nothing
        QVERIFY(!backend.noticeMessage().contains("Still downloading"));

        // An unselected tile drags only itself.
        backend.clearSelection();
        backend.beginDragOut(1);
        QTRY_COMPARE(launched.size(), 2);
        QCOMPARE(stagedFiles(1), QStringList({"IMG_0002.jpg=display-b"}));

        // Released while the files are being staged: no drag, and the copies are not kept.
        const auto batches = [&] {
            return QDir(backend.dragStagingRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        };
        const QStringList kept = batches();
        QCOMPARE(kept.size(), 2);
        backend.beginDragOut(1);
        backend.endDragGesture();
        QTest::qWait(300);
        QCOMPARE(launched.size(), 2);
        QTRY_COMPARE(batches(), kept);

        // Released before the download lands: a notice, and no drag when it does land.
        backend.clearNotice();
        backend.beginDragOut(3);
        QVERIFY(backend.dragOutPreparing());
        QTRY_VERIFY(QGuiApplication::overrideCursor() != nullptr); // off-thread lookup finished and download queued
        backend.endDragGesture();
        QVERIFY(!backend.dragOutPreparing());
        QVERIFY(backend.noticeMessage().contains("Still downloading"));
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("cache/display/dd/ee/slow.jpg")));
        QTest::qWait(300);
        QCOMPARE(launched.size(), 2);
        // It kept downloading, so the next drag of it goes out.
        backend.beginDragOut(3);
        QTRY_COMPARE(launched.size(), 3);
        QCOMPARE(stagedFiles(2), QStringList({"IMG_0004.jpg=display-slow"}));

        // A failed download shows its reason and leaves nothing waiting.
        backend.beginDragOut(4);
        QTRY_COMPARE(backend.errorMessage(), QString("CDN said no"));
        QVERIFY(!backend.dragOutPreparing());
        QTest::qWait(100);
        QCOMPARE(launched.size(), 3);

        // Select All drags the whole view less the photos taken out; one taken out drags only itself.
        backend.clearNotice();
        backend.selectAll();
        backend.toggleSelected(4); // "bad" never downloads
        backend.beginDragOut(1);
        QCOMPARE(backend.dragOutCount(), 4);
        QTRY_COMPARE(launched.size(), 4);
        QCOMPARE(stagedFiles(3), QStringList({"IMG_0001.jpg=display-a", "IMG_0002.jpg=display-b",
                                              "IMG_0001_1.jpg=display-c", "IMG_0004.jpg=display-slow"}));
        backend.endDragGesture();
        backend.toggleSelected(3);
        backend.beginDragOut(3);
        QTRY_COMPARE(launched.size(), 5);
        QCOMPARE(stagedFiles(4), QStringList({"IMG_0004.jpg=display-slow"}));
    }

    // #152: one export ends in one message that counts every photo, whatever order the cached
    // copies, downloads and failures finish in.
    void backendExportReportsOneResult() {
        ExportHarness h;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        // A failure, then successes.
        QString out = h.exportTo("one", {0, 1, 2});
        QTRY_COMPARE(backend.noticeMessage(), QString("Downloading 2 originals for export…"));
        QVERIFY(h.waitForFetch("original a") && h.waitForFetch("original b"));
        QTRY_COMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});
        QVERIFY(h.sidecar("fail a"));
        QTRY_VERIFY(backend.debugLogs().join('\n').contains("icloud|a original"));
        QCOMPARE(backend.errorMessage(), QString()); // still waiting for b
        QVERIFY(h.sidecar("ready b"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 2 of 3 photos. CDN said no"));
        QCOMPARE(filesIn(out), QStringList({"b.HEIC=original-b", "cached.HEIC=original-cached"}));

        // A success, then a failure. "a" can be tried again.
        out = h.exportTo("two", {3, 1});
        QVERIFY(h.waitForFetch("original c") && h.waitForFetch("original a", 2));
        QVERIFY(h.sidecar("ready c"));
        QTRY_COMPARE(filesIn(out), QStringList{"c.HEIC=original-c"});
        QVERIFY(backend.errorMessage().isEmpty());
        QVERIFY(h.sidecar("fail a"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 1 of 2 photos. CDN said no"));

        // Every photo fails.
        h.exportTo("three", {1, 4});
        QVERIFY(h.waitForFetch("original a", 3) && h.waitForFetch("original d"));
        QVERIFY(h.sidecar("fail a"));
        QVERIFY(h.sidecar("fail d"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 0 of 2 photos. CDN said no"));

        // Every photo works.
        h.exportTo("four", {0, 4});
        QVERIFY(h.waitForFetch("original d", 2));
        QVERIFY(h.sidecar("ready d"));
        QTRY_COMPARE(backend.noticeMessage(), QString("Exported 2 photos"));
        QCOMPARE(backend.errorMessage(), QString());

        // One photo, by name.
        h.exportTo("five", {5});
        QVERIFY(h.waitForFetch("original e"));
        QVERIFY(h.sidecar("fail e"));
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t export single.heic. CDN said no"));
        out = h.exportTo("five", {5});
        QVERIFY(h.waitForFetch("original e", 2));
        QVERIFY(h.sidecar("ready e"));
        QTRY_COMPARE(backend.noticeMessage(), QString("Exported single.heic"));
        QCOMPARE(filesIn(out), QStringList{"single.heic=original-e"});

        // The folder goes away before the download lands.
        out = h.exportTo("six", {0, 6});
        QVERIFY(h.waitForFetch("original f"));
        QTRY_COMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});
        QVERIFY(QDir(out).removeRecursively());
        QVERIFY(h.sidecar("ready f"));
        QTRY_VERIFY2(backend.errorMessage().startsWith("Exported 1 of 2 photos. "), qPrintable(backend.errorMessage()));
    }

    void backendOverlappingExportsKeepTheirResults() {
        ExportHarness h;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        // The same photo in two exports: one download serves both.
        const QString one = h.exportTo("one", {1, 2});
        const QString two = h.exportTo("two", {1, 3});
        QVERIFY(h.waitForFetch("original a", 2) && h.waitForFetch("original b") && h.waitForFetch("original c"));
        QVERIFY(h.sidecar("ready a"));
        QTRY_COMPARE(filesIn(one), QStringList{"a.HEIC=original-a"});
        QTRY_COMPARE(filesIn(two), QStringList{"a.HEIC=original-a"});
        // The second export's success must not hide the first one's failure.
        QVERIFY(h.sidecar("fail b"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 1 of 2 photos. CDN said no"));
        QVERIFY(h.sidecar("ready c"));
        QTRY_COMPARE(backend.errorMessage(),
                     QString("Exported 1 of 2 photos. CDN said no\nExported 2 photos"));

        // Dismissed is dismissed: a later success is a plain notice.
        backend.clearNotice();
        h.exportTo("three", {0, 1});
        QTRY_COMPARE(backend.noticeMessage(), QString("Exported 2 photos"));
        QCOMPARE(backend.errorMessage(), QString());

        // Into one folder, a name still being downloaded is taken.
        const QString shared = h.exportTo("shared", {4, 5});
        h.exportTo("shared", {4, 6});
        QVERIFY(h.waitForFetch("original d", 2));
        QVERIFY(h.sidecar("ready d"));
        QTRY_COMPARE(filesIn(shared), QStringList({"d.HEIC=original-d", "d_1.HEIC=original-d"}));
    }

    // #17: copies for other apps are private files of their own under the real name, and are
    // swept once nobody has touched them for a while. Nothing else in the shared root goes.
    void handoutCopiesArePrivateAndSweptByAge() {
        namespace handout = chitra::handout;
        QTemporaryDir dir(QStringLiteral("/dev/shm/chitra-test-XXXXXX")); // tmpfs: no reflinks to hide a shared inode
        if (!dir.isValid())
            QSKIP("needs a writable /dev/shm");
        const QString root = dir.filePath("root");
        QVERIFY(QDir().mkpath(root));
        const QString cached = dir.filePath("ab12.heic");
        QVERIFY(write(cached, "cached-bytes"));
        QVERIFY(QFile::setPermissions(cached, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::ReadOther));

        QString err;
        const QString first = handout::create(root, cached, "IMG 1; rm -rf $HOME.HEIC", &err);
        QVERIFY2(!first.isEmpty(), qPrintable(err));
        QCOMPARE(QFileInfo(first).fileName(), QString("IMG 1; rm -rf $HOME.HEIC"));
        QCOMPARE(readFile(first), QByteArray("cached-bytes"));
        struct stat st{};
        QCOMPARE(::stat(QFile::encodeName(first).constData(), &st), 0);
        QCOMPARE(st.st_nlink, nlink_t(1));
        QCOMPARE(st.st_mode & 0777, mode_t(0600));
        QCOMPARE(::stat(QFile::encodeName(QFileInfo(first).path()).constData(), &st), 0);
        QCOMPARE(st.st_mode & 0777, mode_t(0700));

        // The same photo again is another file; changing or deleting one leaves the rest alone.
        const QString second = handout::create(root, cached, "IMG 1; rm -rf $HOME.HEIC", &err);
        QVERIFY(second != first);
        QVERIFY(write(first, "edited"));
        QVERIFY(QFile::remove(second));
        QCOMPARE(readFile(cached), QByteArray("cached-bytes"));

        // A JPEG that iCloud named .HEIC opens as what it is.
        const QString jpeg = dir.filePath("cd34.heic");
        QVERIFY(write(jpeg, "\xFF\xD8\xFF\xE0jpeg"));
        const QString renamed = handout::create(root, jpeg, "IMG_2.HEIC", &err);
        QCOMPARE(QFileInfo(renamed).fileName(), QString("IMG_2.jpg"));

        // A failed copy says why and leaves nothing.
        const auto count = [&] { return QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(); };
        QCOMPARE(count(), 3);
        QVERIFY(handout::create(root, dir.filePath("gone.heic"), "gone.heic", &err).isEmpty());
        QVERIFY(!err.isEmpty());
        QCOMPARE(count(), 3);
        handout::remove(second);
        QCOMPARE(count(), 2);

        // Age counts from the last change to the file, also one made in place: "first" was
        // edited a moment ago in an old directory.
        const auto age = [](const QString &path, qint64 hours) {
            const time_t then = QDateTime::currentSecsSinceEpoch() - hours * 3600;
            const timespec times[2] = {{then, 0}, {then, 0}};
            return ::utimensat(AT_FDCWD, QFile::encodeName(path).constData(), times, 0) == 0;
        };
        const QString other = root + "/someone-elses";
        const QString outside = dir.filePath("outside");
        QVERIFY(QDir().mkpath(other) && QDir().mkpath(outside) && write(outside + "/keep", "keep"));
        QVERIFY(QFile::link(outside, root + "/chitra-open-link"));
        QVERIFY(age(other, 100) && age(outside, 100));
        QVERIFY(age(QFileInfo(first).path(), 100));
        QVERIFY(age(renamed, 23) && age(QFileInfo(renamed).path(), 23));
        QCOMPARE(handout::prune(root), 0);
        QVERIFY(age(renamed, 25) && age(QFileInfo(renamed).path(), 25));
        QCOMPARE(handout::prune(root), 1);
        QVERIFY(!QFileInfo::exists(renamed));
        QCOMPARE(readFile(first), QByteArray("edited"));
        QVERIFY(QFileInfo::exists(other));
        QCOMPARE(readFile(outside + "/keep"), QByteArray("keep"));
    }

    // #17: Open with… gives the desktop's app chooser a copy of exactly the photo asked for.
    // Cancelling is silent; errors say why and the next try works.
    void openWithHandsTheOriginalToTheAppChooser() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        FakePortal portal(service);
        QVERIFY(portal.start());
        ExportHarness h;
        h.portalService = service;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;
        const auto copies = [&] {
            return QDir(h.dir.filePath("handout")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size();
        };
        const auto cachedBytes = [&] {
            chitra::CatalogDb db(h.dir.filePath("data/catalog.db"));
            if (!db.open())
                return QByteArray();
            chitra::CacheManager cache(&db, h.dir.filePath("cache"));
            return readFile(cache.lookupPath("icloud|cached", chitra::CacheTier::Original, false));
        };

        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 1);
        const FakePortal::Opened opened = portal.opened().at(0);
        QCOMPARE(QFileInfo(opened.path).fileName(), QString("cached.HEIC"));
        QCOMPARE(opened.bytes, QByteArray("original-cached"));
        QCOMPARE(opened.options.value("ask").toBool(), true);
        QVERIFY(!opened.writable);
        QVERIFY(opened.path.startsWith(h.dir.filePath("handout/")));
        // The other app edits, then deletes, its file.
        QVERIFY(write(opened.path, "edited by another app"));
        QCOMPARE(cachedBytes(), QByteArray("original-cached"));
        QVERIFY(QFile::remove(opened.path));
        QCOMPARE(cachedBytes(), QByteArray("original-cached"));
        QCOMPARE(copies(), 1); // only age removes what an app was given

        // Cancelled: no message, no copy left.
        portal.openResponse = 1;
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 2);
        QTRY_COMPARE(copies(), 1);
        QCOMPARE(backend.errorMessage(), QString());
        QCOMPARE(backend.noticeMessage(), QString());

        // The chooser fails, then the call itself; then it works again.
        portal.openResponse = 2;
        backend.openWith(0);
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t open cached.HEIC. The app chooser couldn’t be opened."));
        portal.openError = "Out of patience";
        backend.openWith(0);
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t open cached.HEIC. Out of patience"));
        QTRY_COMPARE(copies(), 1);
        portal.openError.clear();
        portal.openResponse = 0;
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 4);
        QCOMPARE(backend.errorMessage(), QString()); // the old failure is answered
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-cached"));

        // Not downloaded yet: fetched first. A failed download says so; trying again works.
        backend.openWith(1);
        QTRY_COMPARE(backend.noticeMessage(), QString("Downloading original to open it…"));
        QVERIFY(h.waitForFetch("original a"));
        QVERIFY(h.sidecar("fail a"));
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t open a.HEIC. CDN said no"));
        backend.openWith(1);
        QVERIFY(h.waitForFetch("original a", 2));
        QVERIFY(h.sidecar("ready a"));
        QTRY_COMPARE(portal.opened().size(), 5);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-a"));
        QCOMPARE(QFileInfo(portal.opened().last().path).fileName(), QString("a.HEIC"));

        // The newest request wins over one still downloading, and over an open chooser.
        portal.holdOpen = true;
        backend.openWith(2);
        backend.openWith(3);
        QVERIFY(h.waitForFetch("original c"));
        QVERIFY(h.sidecar("ready b"));
        QVERIFY(h.sidecar("ready c"));
        QTRY_COMPARE(portal.opened().size(), 6);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-c"));
        const QString earlier = portal.opened().last().path;
        const int closed = int(portal.closed().size());
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 7);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-cached"));
        QTRY_COMPARE(portal.closed().size(), closed + 1);
        // An app may have been chosen just before, with the portal's answer still on its way:
        // its copy must not vanish.
        QCOMPARE(readFile(earlier), QByteArray("original-c"));

        // Pressed again and again: one chooser, for the last one, and no pile of copies.
        const auto before = copies();
        for (int i = 0; i < 20; ++i)
            backend.openWith(i % 2);
        QTRY_COMPARE(portal.opened().size(), 8);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-a"));
        QTRY_COMPARE(copies(), before + 1);

        // The portal dies with the chooser open.
        backend.clearNotice();
        portal.stop();
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t open a.HEIC. The app chooser couldn’t be opened."));
    }

    // #17: a download that can't arrive ends with a message instead of a wait, and works after
    // signing in again.
    void openWithOfflineSaysWhyAndRecovers() {
        const QString gone = "Couldn’t open a.HEIC. Sign in to iCloud to download this.";
        QList<QUrl> opened;
        ExportHarness h;
        h.openUrl = [&](const QUrl &url) { opened << url; return true; };
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        backend.openWith(1);
        QVERIFY(h.waitForFetch("original a"));
        QVERIFY(h.sidecar("auth session_expired"));
        QTRY_COMPARE(backend.errorMessage(), gone);
        backend.clearNotice();
        backend.openWith(1);
        QTRY_COMPARE(backend.errorMessage(), gone);
        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        backend.openWith(1);
        QVERIFY(h.waitForFetch("original a", 2));
        QVERIFY(h.sidecar("ready a"));
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(readFile(opened.at(0).toLocalFile()), QByteArray("original-a"));

        // The sidecar crashes while it downloads: nothing opens when it is back.
        backend.openWith(2);
        QVERIFY(h.waitForFetch("original b"));
        QVERIFY(h.sidecar("crash now"));
        QVERIFY(h.waitForAuth("offline"));
        QTRY_VERIFY(!backend.errorMessage().isEmpty());
        QCOMPARE(opened.size(), 1);
    }

    // #17: without an app chooser the copy goes to the default app, and says so; with neither,
    // the message says what to install.
    void openWithoutAnAppChooserUsesTheDefaultApp() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QList<QUrl> opened;
        bool openerWorks = true;
        ExportHarness h;
        h.portalService = service;
        h.openUrl = [&](const QUrl &url) { opened << url; return openerWorks; };
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;
        const QString sent = "No app chooser is available, so cached.HEIC was sent to its default app.";

        // No portal at all.
        backend.openWith(0);
        QTRY_COMPARE(backend.noticeMessage(), sent);
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.at(0).fileName(), QString("cached.HEIC"));
        QCOMPARE(readFile(opened.at(0).toLocalFile()), QByteArray("original-cached"));

        // A portal without an app chooser for this desktop.
        FakePortal portal(service);
        portal.appChooser = false;
        QVERIFY(portal.start());
        backend.clearNotice();
        backend.openWith(0);
        QTRY_COMPARE(backend.noticeMessage(), sent);
        QCOMPARE(opened.size(), 2);

        openerWorks = false;
        backend.openWith(0);
        QTRY_VERIFY2(backend.errorMessage().contains("xdg-desktop-portal-gtk"), qPrintable(backend.errorMessage()));
        QTRY_VERIFY(!QFileInfo::exists(opened.last().toLocalFile()));

        // A backend is installed: the chooser opens without restarting the app.
        portal.appChooser = true;
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 1);
        QCOMPARE(opened.size(), 3);
    }

    // Downloads that can no longer arrive end the export instead of leaving it waiting.
    void backendExportFinishesWhenICloudGoesAway() {
        const QString gone = "Sign in to iCloud to download this.";
        ExportHarness h;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        QString out = h.exportTo("expired", {0, 1});
        QVERIFY(h.waitForFetch("original a"));
        QTRY_COMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});
        QVERIFY(h.sidecar("auth session_expired"));
        QTRY_COMPARE(backend.errorMessage(), "Exported 1 of 2 photos. " + gone);
        QCOMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});

        // Started while signed out: the sidecar would queue it until the next sign-in.
        backend.clearNotice();
        h.exportTo("still-expired", {0, 1});
        QTRY_COMPARE(backend.errorMessage(), "Exported 1 of 2 photos. " + gone);
        backend.clearNotice();
        h.exportTo("still-expired-single", {1});
        QTRY_COMPARE(backend.errorMessage(), "Couldn’t export single.heic. " + gone);

        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        backend.clearNotice();
        h.exportTo("signed-out", {1, 2});
        QVERIFY(h.waitForFetch("original a", 2) && h.waitForFetch("original b"));
        backend.signOut();
        QTRY_COMPARE(backend.errorMessage(), "Exported 0 of 2 photos. " + gone);

        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        backend.clearNotice();
        h.exportTo("crashed", {1, 2});
        QVERIFY(h.waitForFetch("original a", 3) && h.waitForFetch("original b", 2));
        QVERIFY(h.sidecar("crash now"));
        QVERIFY(h.waitForAuth("offline"));
        QTRY_VERIFY2(backend.errorMessage().contains("Sync stopped unexpectedly"), qPrintable(backend.errorMessage()));
        QVERIFY2(backend.errorMessage().startsWith("Exported 0 of 2 photos. Can’t reach iCloud right now."), qPrintable(backend.errorMessage()));
    }

    void cachePathContainmentAndExportDotfileSanitization() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath("catalog.db");
        const QString cacheRoot = dir.filePath("cache");
        QDir().mkpath(cacheRoot);
        const QString outsideFile = dir.filePath("outside.txt");
        {
            QFile out(outsideFile);
            QVERIFY(out.open(QIODevice::WriteOnly));
            out.write("keep-me");
        }

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, cacheRoot);

        // Registering or looking up an escaping or absolute rel_path must fail and never delete outside files.
        QVERIFY(cache.registerExistingFile("esc1", chitra::CacheTier::Original, "../outside.txt").isEmpty());
        QVERIFY(cache.registerExistingFile("esc2", chitra::CacheTier::Original, outsideFile).isEmpty());
        db.recordCacheEntry("esc1", chitra::CacheTier::Original, "../outside.txt", 7, 1);
        db.recordCacheEntry("esc2", chitra::CacheTier::Display, outsideFile, 7, 2);
        QVERIFY(cache.lookupPath("esc1", chitra::CacheTier::Original, false).isEmpty());
        QVERIFY(cache.lookupPath("esc2", chitra::CacheTier::Display, false).isEmpty());
        QCOMPARE(cache.clearOriginalsTier(), 2);
        QVERIFY(QFileInfo::exists(outsideFile));

        // Remote filenames starting with '.' must not produce hidden dotfiles on export.
        QCOMPARE(chitra::sanitizeExportFilename(".bashrc", "asset-1"), QString("bashrc"));
        QCOMPARE(chitra::sanitizeExportFilename("...secret.jpg", "asset-1"), QString("secret.jpg"));
        QCOMPARE(chitra::sanitizeExportFilename("...", "asset-1"), QString("asset-1.jpg"));
        // Longer than a file system takes: cut between characters, extension kept.
        const QString cut = chitra::sanitizeExportFilename(QString::fromUtf8("🏔").repeated(100) + ".HEIC", "asset-1");
        QVERIFY(cut.toUtf8().size() <= 240 && cut.toUtf8().size() > 230);
        QCOMPARE(cut, QString::fromUtf8("🏔").repeated((cut.size() - 5) / 2) + ".HEIC");
        QVERIFY(chitra::sanitizeExportFilename("a." + QString(400, 'x'), "asset-1").size() <= 240);
    }

    // #528 / #537: a large cached selection's file and checksum lookups run off the GUI thread,
    // never querying SQLite on the GUI thread, and releasing early cancels cleanly.
    void dragLargeCachedSelectionRunsOffTheGuiThread() {
        constexpr int kCount = 5000;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto opts0 = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts0.dataDir) && QDir().mkpath(opts0.cacheDir));
        const QString dbPath = QDir(opts0.dataDir).filePath("catalog.db");
        const QString rel = QStringLiteral("originals/ab/cd/shared.jpg");
        const QString abs = QDir(opts0.cacheDir).filePath(rel);
        QVERIFY(QDir().mkpath(QFileInfo(abs).absolutePath()));
        QVERIFY(writeTestImage(abs, Qt::green, 32, 24));
        const qint64 bytes = QFileInfo(abs).size();
        QVERIFY(seedICloudCatalog(dbPath, {}));
        const QByteArray seq = "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < "
            + QByteArray::number(kCount) + "), p AS (SELECT i, printf('%05d', i) AS id FROM n) ";
        QVERIFY(execSql(dbPath, "BEGIN;"
            + seq + "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum, thumb_checksum) "
            "SELECT 'icloud', 'm' || id, 'IMG_' || id || '.JPG', 'image', 32, 24, 'orig_' || id, 'th_' || id FROM p;"
            + seq + "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, added_epoch_ms) "
            "SELECT 'icloud', 'a' || id, 'PrimarySync', 'm' || id, 1765000000000 - i, 20261130 - i / 500, 1 FROM p;"
            + seq + "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
            "SELECT 'orig_' || id, 'original', '" + rel.toUtf8() + "', " + QByteArray::number(bytes) + ", 1 FROM p;"
            "COMMIT;"));

        QThreadPool *pool = nullptr;
        auto opts = opts0;
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), kCount);
        QVERIFY(pool->waitForDone(10000));

        QList<QList<QUrl>> launched;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &) { launched.push_back(urls); });

        struct Trace {
            QThread *gui = QThread::currentThread();
            std::atomic<int> guiSql{0};
        } trace;
        sqlite3 *shared = backend.database()->handle();
        sqlite3_trace_v2(shared, SQLITE_TRACE_STMT, [](unsigned, void *ctx, void *, void *) {
            auto *t = static_cast<Trace *>(ctx);
            if (QThread::currentThread() == t->gui)
                ++t->guiSql;
            return 0;
        }, &trace);
        const auto untrace = qScopeGuard([shared] { sqlite3_trace_v2(shared, 0, nullptr, nullptr); });

        backend.selectAll();
        QCOMPARE(backend.selectedCount(), kCount);

        backend.beginDragOut(0);
        QCOMPARE(trace.guiSql.load(), 0);
        QVERIFY(backend.dragOutPreparing());
        QCOMPARE(backend.dragOutCount(), kCount);
        // Releasing early cancels the lookup/staging cleanly without launching a drag.
        backend.endDragGesture();
        QVERIFY(!backend.dragOutPreparing());
        QVERIFY(pool->waitForDone(15000));
        QCoreApplication::processEvents();
        QCOMPARE(launched.size(), 0);

        // Full drag of a large cached selection completes off-thread and hands over all files.
        backend.beginDragOut(0);
        QCOMPARE(trace.guiSql.load(), 0);
        // The waits for 5,000 staged files guard against a hang, not a speed: a sanitizer build on
        // a busy runner has needed more than 20 s.
        constexpr int kStageAllMs = 90000;
        QTRY_COMPARE_WITH_TIMEOUT(launched.size(), 1, kStageAllMs);
        QCOMPARE(launched.at(0).size(), kCount);
        QCOMPARE(QFileInfo(launched.at(0).first().toLocalFile()).fileName(), QString("IMG_00000.JPG"));
        QCOMPARE(QFileInfo(launched.at(0).last().toLocalFile()).fileName(), QString("IMG_04999.JPG"));

        // #528: copying the same 5,000-photo cached selection also runs off the GUI thread,
        // with zero GUI-thread SQL, and puts all staged files on the clipboard.
        QGuiApplication::clipboard()->clear();
        backend.clearNotice();
        backend.copyAssetToClipboard();
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(QGuiApplication::clipboard()->mimeData()
                                     && QGuiApplication::clipboard()->mimeData()->urls().size() == kCount,
                                 kStageAllMs);
        QCOMPARE(backend.noticeMessage(), QString("Copied %1 photos").arg(QLocale().toString(kCount)));
        const QMimeData *copiedMime = QGuiApplication::clipboard()->mimeData();
        QCOMPARE(QFileInfo(copiedMime->urls().first().toLocalFile()).fileName(), QString("IMG_00000.JPG"));
        QCOMPARE(QFileInfo(copiedMime->urls().last().toLocalFile()).fileName(), QString("IMG_04999.JPG"));
    }

    // #537: video open, clipboard copy (photo & video), open-with, export and drag-out resolve
    // original/edited checksums via CatalogDb::getAsset on m_ioPool with zero GUI-thread SQL,
    // and a newer clipboard copy supersedes one whose lookup is still queued.
    void allChecksumDependentActionsResolveOffTheGuiThread() {
        using chitra::CacheTier;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("cache"))
                && QDir().mkpath(dir.filePath("out")) && QDir().mkpath(dir.filePath("handout")));
        const auto jpeg = [](QRgb color) {
            QImage img(24, 16, QImage::Format_RGB32);
            img.fill(color);
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            img.save(&buffer, "JPG");
            return bytes;
        };
        const QByteArray editBytes = jpeg(0xffd02040);
        const QByteArray origPhotoBytes = jpeg(0xff2040d0);
        const QByteArray origVideoBytes = QByteArray("video-original-bytes");
        const QString dbPath = dir.filePath("data/catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            const auto make = [](const char *id, const char *name, const char *orig, quint8 flags, qint64 ts) {
                chitra::LightAsset a = lightAsset(id, 20261209, ts);
                a.sourceId = "icloud";
                a.filename = name;
                a.originalChecksum = orig;
                a.flags = flags;
                return a;
            };
            // Grid order newest first: 0 edited, 1 orig-photo, 2 orig-video.
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                make("edited", "IMG_E.JPG", "orig_e", chitra::FlagEdited, 1765000003000LL),
                make("orig-photo", "IMG_O.JPG", "orig_p", chitra::FlagNone, 1765000002000LL),
                make("orig-video", "CLIP.MOV", "orig_v", chitra::FlagVideo, 1765000001000LL),
            }));
            QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_cs' WHERE asset_id = 'edited';"));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("edit_cs", CacheTier::Display, "jpg", editBytes).isEmpty());
            QVERIFY(!cache.storeBytes("orig_e", CacheTier::Original, "JPG", origPhotoBytes).isEmpty());
            QVERIFY(!cache.storeBytes("orig_p", CacheTier::Original, "JPG", origPhotoBytes).isEmpty());
            QVERIFY(!cache.storeBytes("orig_v", CacheTier::Original, "MOV", origVideoBytes).isEmpty());
        }

        QThreadPool *pool = nullptr;
        QList<QUrl> opened;
        auto opts = backendOptions(dir);
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        opts.openUrl = [&](const QUrl &u) { opened << u; return true; };
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), 3);
        QVERIFY(pool->waitForDone(10000));

        // Grid snapshot holds neither editedChecksum nor originalChecksum in RAM.
        for (int i = 0; i < 3; ++i) {
            QCOMPARE(backend.rowModel()->assetDetail(i).editedChecksum, QString());
            QCOMPARE(backend.rowModel()->assetDetail(i).originalChecksum, QString());
        }

        struct Trace {
            QThread *gui = QThread::currentThread();
            std::atomic<int> guiSql{0};
        } trace;
        sqlite3 *shared = backend.database()->handle();
        sqlite3_trace_v2(shared, SQLITE_TRACE_STMT, [](unsigned, void *ctx, void *, void *) {
            auto *t = static_cast<Trace *>(ctx);
            if (QThread::currentThread() == t->gui)
                ++t->guiSql;
            return 0;
        }, &trace);
        const auto untrace = qScopeGuard([shared] { sqlite3_trace_v2(shared, 0, nullptr, nullptr); });

        // 1. Video open resolves original_checksum off the GUI thread.
        backend.openViewer(2);
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QCOMPARE(readFile(QUrl(backend.viewerMediaUrl()).toLocalFile()), origVideoBytes);
        backend.closeViewer();

        // 2. Clipboard copy resolves edited_checksum, original_checksum photo, and original_checksum video.
        QGuiApplication::clipboard()->clear();
        backend.copyAssetToClipboard(0);
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied photo to clipboard"));
        QVERIFY(QGuiApplication::clipboard()->image().pixelColor(4, 4).red() > 180);

        backend.clearNotice();
        backend.copyAssetToClipboard(1);
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied photo to clipboard"));
        QVERIFY(QGuiApplication::clipboard()->image().pixelColor(4, 4).blue() > 180);

        backend.clearNotice();
        backend.copyAssetToClipboard(2);
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied video to clipboard"));
        const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
        QVERIFY(mime && mime->urls().size() == 1);
        QCOMPARE(readFile(mime->urls().first().toLocalFile()), origVideoBytes);

        // 3. Superseded clipboard copy while m_ioPool is busy lands only the newer copy,
        // and cached video playback still opens without waiting for m_ioPool.
        QVERIFY(pool->waitForDone(10000));
        QSemaphore started, release;
        const auto unpark = qScopeGuard([&] { release.release(16); pool->waitForDone(10000); });
        const int workers = pool->maxThreadCount();
        for (int i = 0; i < workers; ++i)
            pool->start([&] { started.release(); release.tryAcquire(1, 10000); });
        QVERIFY(started.tryAcquire(workers, 10000));
        backend.openViewer(2);
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QCOMPARE(readFile(QUrl(backend.viewerMediaUrl()).toLocalFile()), origVideoBytes);
        backend.closeViewer();
        backend.clearNotice();
        backend.copyAssetToClipboard(0); // red edited photo (queued, superseded)
        backend.copyAssetToClipboard(1); // blue original photo (winner)
        release.release(workers);
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied photo to clipboard"));
        QVERIFY(pool->waitForDone(10000));
        QCoreApplication::processEvents();
        QVERIFY(QGuiApplication::clipboard()->image().pixelColor(4, 4).blue() > 180);

        // 4. Open with resolves original_checksum off the GUI thread.
        backend.openWith(1);
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(readFile(opened.first().toLocalFile()), origPhotoBytes);

        // 5. Export resolves original_checksum off the GUI thread.
        picker.nextSavePath = dir.filePath("out/IMG_O.JPG");
        backend.setFocusedIndex(1);
        backend.exportCurrentOrSelected();
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_COMPARE(readFile(dir.filePath("out/IMG_O.JPG")), origPhotoBytes);
    }

    // Builds a minimal valid little-endian TIFF EXIF block containing Make, Model,
    // Orientation, ExifIFD (DateTimeOriginal, PixelXDimension, PixelYDimension), and a GPS IFD
    // with latitude/longitude so preservation and privacy stripping can be asserted byte-for-byte.
    static QByteArray buildSyntheticExifTiff(quint16 orientation = 6, bool withGps = true) {
        QByteArray d;
        auto pushU16 = [&](quint16 v) { d.append(char(v & 0xFF)); d.append(char((v >> 8) & 0xFF)); };
        auto pushU32 = [&](quint32 v) {
            d.append(char(v & 0xFF)); d.append(char((v >> 8) & 0xFF));
            d.append(char((v >> 16) & 0xFF)); d.append(char((v >> 24) & 0xFF));
        };
        auto patchU32 = [&](int off, quint32 v) {
            d[off] = char(v & 0xFF); d[off + 1] = char((v >> 8) & 0xFF);
            d[off + 2] = char((v >> 16) & 0xFF); d[off + 3] = char((v >> 24) & 0xFF);
        };
        auto addEntry = [&](quint16 tag, quint16 type, quint32 count, quint32 valOrOff) {
            pushU16(tag); pushU16(type); pushU32(count); pushU32(valOrOff);
        };

        // Header: II*\0 + IFD0 offset (8)
        d.append("II*\0", 4);
        pushU32(8);

        // IFD0: Make(0x010F), Model(0x0110), Orientation(0x0112), ExifIFD(0x8769), [GPSIFD(0x8825)]
        const quint16 ifd0Count = withGps ? 5 : 4;
        pushU16(ifd0Count);
        const int makeOffPos = d.size() + 8;  addEntry(0x010F, 2, 6, 0);   // "Apple\0"
        const int modelOffPos = d.size() + 8; addEntry(0x0110, 2, 14, 0);  // "iPhone 16 Pro\0"
        addEntry(0x0112, 3, 1, orientation);
        const int exifPtrPos = d.size() + 8;  addEntry(0x8769, 4, 1, 0);
        int gpsPtrPos = -1;
        if (withGps) {
            gpsPtrPos = d.size() + 8;
            addEntry(0x8825, 4, 1, 0);
        }
        pushU32(0); // next IFD = 0

        patchU32(makeOffPos, quint32(d.size()));
        d.append("Apple\0", 6);
        patchU32(modelOffPos, quint32(d.size()));
        d.append("iPhone 16 Pro\0", 14);

        // ExifIFD: DateTimeOriginal(0x9003), PixelXDimension(0xA002), PixelYDimension(0xA003)
        patchU32(exifPtrPos, quint32(d.size()));
        pushU16(3);
        const int dtOffPos = d.size() + 8; addEntry(0x9003, 2, 20, 0);
        addEntry(0xA002, 4, 1, 120);
        addEntry(0xA003, 4, 1, 80);
        pushU32(0);
        patchU32(dtOffPos, quint32(d.size()));
        d.append("2025:09:12 14:30:05\0", 20);

        if (withGps) {
            patchU32(gpsPtrPos, quint32(d.size()));
            pushU16(2);
            // GPSLatitudeRef (0x0001): "N\0" inline
            addEntry(0x0001, 2, 2, quint32('N'));
            // GPSLatitude (0x0002): 3 rationals (37, 46, 29)
            const int latOffPos = d.size() + 8;
            addEntry(0x0002, 5, 3, 0);
            pushU32(0);
            patchU32(latOffPos, quint32(d.size()));
            pushU32(37); pushU32(1);
            pushU32(46); pushU32(1);
            pushU32(29); pushU32(1);
        }
        return d;
    }

    static QByteArray makeJpegWithExif(const QImage &img, const QByteArray &exifTiff) {
        QByteArray raw;
        QBuffer buf(&raw);
        buf.open(QIODevice::WriteOnly);
        img.save(&buf, "JPEG", 95);
        if (exifTiff.isEmpty())
            return raw;
        QByteArray seg;
        const quint16 len = quint16(2 + 6 + exifTiff.size());
        seg.append('\xFF'); seg.append('\xE1');
        seg.append(char((len >> 8) & 0xFF)); seg.append(char(len & 0xFF));
        seg.append("Exif\0\0", 6);
        seg.append(exifTiff);
        return raw.left(2) + seg + raw.mid(2);
    }

    static bool tiffHasTag(const QByteArray &tiff, quint16 wantTag) {
        if (tiff.size() < 8)
            return false;
        const bool le = tiff.startsWith(QByteArray("II*\0", 4));
        if (!le && !tiff.startsWith(QByteArray("MM\0*", 4)))
            return false;
        const auto *p = reinterpret_cast<const uchar *>(tiff.constData());
        const auto u16 = [&](int o) { return le ? quint16(p[o] | (p[o + 1] << 8)) : quint16((p[o] << 8) | p[o + 1]); };
        const auto u32 = [&](int o) {
            return le ? (quint32(p[o]) | (quint32(p[o + 1]) << 8) | (quint32(p[o + 2]) << 16) | (quint32(p[o + 3]) << 24))
                      : ((quint32(p[o]) << 24) | (quint32(p[o + 1]) << 16) | (quint32(p[o + 2]) << 8) | quint32(p[o + 3]));
        };
        const quint32 ifd0 = u32(4);
        if (ifd0 + 2 > quint32(tiff.size()))
            return false;
        const quint16 n = u16(int(ifd0));
        for (quint16 i = 0; i < n; ++i) {
            const int e = int(ifd0) + 2 + i * 12;
            if (e + 12 > tiff.size())
                return false;
            if (u16(e) == wantTag)
                return true;
        }
        return false;
    }

    static quint16 tiffOrientation(const QByteArray &tiff) {
        if (tiff.size() < 8)
            return 0;
        const bool le = tiff.startsWith(QByteArray("II*\0", 4));
        const auto *p = reinterpret_cast<const uchar *>(tiff.constData());
        const auto u16 = [&](int o) { return le ? quint16(p[o] | (p[o + 1] << 8)) : quint16((p[o] << 8) | p[o + 1]); };
        const auto u32 = [&](int o) {
            return le ? (quint32(p[o]) | (quint32(p[o + 1]) << 8) | (quint32(p[o + 2]) << 16) | (quint32(p[o + 3]) << 24))
                      : ((quint32(p[o]) << 24) | (quint32(p[o + 1]) << 16) | (quint32(p[o + 2]) << 8) | quint32(p[o + 3]));
        };
        const quint32 ifd0 = u32(4);
        const quint16 n = u16(int(ifd0));
        for (quint16 i = 0; i < n; ++i) {
            const int e = int(ifd0) + 2 + i * 12;
            if (u16(e) == 0x0112)
                return u16(e + 8);
        }
        return 0;
    }

    void exportImageFormatsSizingAndOrientation() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // Create a 120x80 landscape JPEG with EXIF Orientation=6 (90° CW -> displayed 80x120 portrait).
        QImage srcImg(120, 80, QImage::Format_RGB32);
        srcImg.fill(QColor(220, 40, 60));
        const QString srcJpg = dir.filePath("rotated.jpg");
        QVERIFY(write(srcJpg, makeJpegWithExif(srcImg, buildSyntheticExifTiff(6, true))));

        // Create a PNG with transparency so JPEG alpha-flattening vs PNG alpha preservation is verified.
        QImage alphaImg(64, 48, QImage::Format_ARGB32);
        alphaImg.fill(Qt::transparent);
        alphaImg.setPixelColor(10, 10, QColor(30, 120, 210, 255));
        const QString srcPng = dir.filePath("alpha.png");
        QVERIFY(alphaImg.save(srcPng, "PNG"));

        QString err;
        PhotoMeta meta;
        meta.title = "Sunset";
        meta.captureEpochMs = 1757687405000LL;
        meta.tzOffsetSec = 0;

        // 1. JPEG: auto-orients 120x80 (rot 6) -> 80x120, flattens transparent PNG onto white, downscales without upscaling.
        Options opt;
        opt.format = Format::Jpeg;
        opt.jpegQuality = 92;
        const QString outJpg = dir.filePath("out.jpg");
        QVERIFY2(exportSingleImage(srcJpg, outJpg, opt, meta, &err), qPrintable(err));
        QImage decodedJpg(outJpg);
        QCOMPARE(decodedJpg.size(), QSize(80, 120));
        QVERIFY(decodedJpg.pixelColor(40, 60).red() > 190);

        const QString outFlatJpg = dir.filePath("flat.jpg");
        QVERIFY2(exportSingleImage(srcPng, outFlatJpg, opt, meta, &err), qPrintable(err));
        QImage flatImg(outFlatJpg);
        QCOMPARE(flatImg.size(), QSize(64, 48));
        QVERIFY(flatImg.pixelColor(0, 0).red() > 240 && flatImg.pixelColor(0, 0).green() > 240 && flatImg.pixelColor(0, 0).blue() > 240);

        // Downscale to maxEdge 60 -> 40x60; never upscale when maxEdge 2048 > 120.
        opt.maxEdgePx = 60;
        const QString outSmall = dir.filePath("small.jpg");
        QVERIFY2(exportSingleImage(srcJpg, outSmall, opt, meta, &err), qPrintable(err));
        QCOMPARE(QImage(outSmall).size(), QSize(40, 60));

        opt.maxEdgePx = 2048;
        const QString outNoUpscale = dir.filePath("noupscale.jpg");
        QVERIFY2(exportSingleImage(srcJpg, outNoUpscale, opt, meta, &err), qPrintable(err));
        QCOMPARE(QImage(outNoUpscale).size(), QSize(80, 120));

        // 2. PNG: preserves transparency from RGBA source, outputs upright dimensions.
        opt.format = Format::Png;
        opt.maxEdgePx = 0;
        const QString outPng = dir.filePath("out.png");
        QVERIFY2(exportSingleImage(srcPng, outPng, opt, meta, &err), qPrintable(err));
        QImage decodedPng(outPng);
        QVERIFY(decodedPng.hasAlphaChannel());
        QCOMPARE(decodedPng.pixelColor(0, 0).alpha(), 0);
        QCOMPARE(decodedPng.pixelColor(10, 10), QColor(30, 120, 210, 255));

        // 3. TIFF: LZW lossless, round-trips pixels via QImageReader.
        opt.format = Format::Tiff;
        const QString outTiff = dir.filePath("out.tiff");
        QVERIFY2(exportSingleImage(srcJpg, outTiff, opt, meta, &err), qPrintable(err));
        QImage decodedTiff(outTiff);
        QCOMPARE(decodedTiff.size(), QSize(80, 120));
        QVERIFY(decodedTiff.pixelColor(40, 60).red() > 190);
        const QByteArray tiffBytes = readFile(outTiff);
        QVERIFY(tiffBytes.startsWith(QByteArray("II*\0", 4)) || tiffBytes.startsWith(QByteArray("MM\0*", 4)));

        // 4. PDF: Fit to photo, Letter, A4, plus multi-page combined PDF.
        opt.format = Format::Pdf;
        opt.pdfPageSize = PdfPageSize::Fit;
        const QString outPdfFit = dir.filePath("fit.pdf");
        QVERIFY2(exportSingleImage(srcJpg, outPdfFit, opt, meta, &err), qPrintable(err));
        const QByteArray fitBytes = readFile(outPdfFit);
        QVERIFY(fitBytes.startsWith("%PDF-1.4\n"));
        QVERIFY(fitBytes.contains("/Filter /DCTDecode"));
        QVERIFY(fitBytes.contains("/Count 1"));
        QVERIFY(fitBytes.contains("/MediaBox [0 0 528.00 792.00]")); // 80:120 portrait scaled to 792pt long edge
        QVERIFY(fitBytes.contains("/Info "));
        QVERIFY(fitBytes.contains("%%EOF"));

        opt.pdfPageSize = PdfPageSize::A4;
        opt.includeMetadata = false;
        const QString outPdfA4 = dir.filePath("a4.pdf");
        QVERIFY2(exportSingleImage(srcPng, outPdfA4, opt, meta, &err), qPrintable(err));
        const QByteArray a4Bytes = readFile(outPdfA4);
        QVERIFY(a4Bytes.contains("/MediaBox [0 0 841.89 595.28]")); // landscape 64x48 auto-orients A4 landscape
        QVERIFY(!a4Bytes.contains("/Info ")); // metadata stripped

        // Multi-page combined PDF
        opt.pdfPageSize = PdfPageSize::Letter;
        opt.includeMetadata = true;
        const QString outMulti = dir.filePath("combined.pdf");
        PdfDocumentExporter pdf;
        QVERIFY2(pdf.begin(outMulti, opt, "Trip", meta.captureEpochMs, 0, &err), qPrintable(err));
        QVERIFY2(pdf.addImagePage(srcJpg, &err), qPrintable(err));
        QVERIFY2(pdf.addImagePage(srcPng, &err), qPrintable(err));
        QCOMPARE(pdf.pageCount(), 2);
        QVERIFY2(pdf.finish(&err), qPrintable(err));
        const QByteArray multiBytes = readFile(outMulti);
        QVERIFY(multiBytes.contains("/Count 2"));
        QVERIFY(multiBytes.contains("/MediaBox [0 0 612.00 792.00]")); // page 1 portrait Letter
        QVERIFY(multiBytes.contains("/MediaBox [0 0 792.00 612.00]")); // page 2 landscape Letter
    }

    void exportPreservesAndStripsExifAndLocationAcrossFormats() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        QImage srcImg(100, 60, QImage::Format_RGB32);
        srcImg.fill(QColor(40, 140, 200));
        const QString srcJpg = dir.filePath("with-gps.jpg");
        QVERIFY(write(srcJpg, makeJpegWithExif(srcImg, buildSyntheticExifTiff(6, true))));

        PhotoMeta meta;
        meta.captureEpochMs = 1757687405000LL;
        QString err;

        // 1. Default (includeMetadata=true, includeLocation=true): preserves EXIF + GPS, resets Orientation to 1.
        for (Format fmt : {Format::Jpeg, Format::Png, Format::Tiff}) {
            Options opt;
            opt.format = fmt;
            opt.includeMetadata = true;
            opt.includeLocation = true;
            const QString out = dir.filePath("keep." + formatExtension(fmt));
            QVERIFY2(exportSingleImage(srcJpg, out, opt, meta, &err), qPrintable(err));
            QCOMPARE(QImage(out).size(), QSize(60, 100)); // rotated upright

            if (fmt == Format::Jpeg) {
                const QByteArray tiff = extractExifTiffBlock(out);
                QVERIFY(!tiff.isEmpty());
                QCOMPARE(tiffOrientation(tiff), quint16(1));
                QVERIFY(tiffHasTag(tiff, 0x8825)); // GPS kept
                const chitra::ExifInfo exif = chitra::ExifReader::readFile(out);
                QCOMPARE(exif.cameraName(), QString("Apple iPhone 16 Pro"));
                QCOMPARE(exif.dateTimeOriginal, QString("2025:09:12 14:30:05"));
            } else if (fmt == Format::Png) {
                const QByteArray tiff = extractExifTiffBlock(out);
                QVERIFY(!tiff.isEmpty());
                QCOMPARE(tiffOrientation(tiff), quint16(1));
                QVERIFY(tiffHasTag(tiff, 0x8825));
                QVERIFY(tiff.contains("iPhone 16 Pro"));
            } else if (fmt == Format::Tiff) {
                const QByteArray tiffBytes = readFile(out);
                QVERIFY(tiffHasTag(tiffBytes, 0x8769)); // ExifIFD merged into TIFF IFD0
                QVERIFY(tiffHasTag(tiffBytes, 0x8825)); // GPSIFD merged into TIFF IFD0
                QVERIFY(tiffBytes.contains("iPhone 16 Pro"));
            }
        }

        // 2. Privacy mode: includeMetadata=true, includeLocation=false -> EXIF stays, GPS completely stripped.
        for (Format fmt : {Format::Jpeg, Format::Png, Format::Tiff}) {
            Options opt;
            opt.format = fmt;
            opt.includeMetadata = true;
            opt.includeLocation = false;
            const QString out = dir.filePath("nogps." + formatExtension(fmt));
            QVERIFY2(exportSingleImage(srcJpg, out, opt, meta, &err), qPrintable(err));
            QCOMPARE(QImage(out).size(), QSize(60, 100));

            if (fmt == Format::Jpeg || fmt == Format::Png) {
                const QByteArray tiff = extractExifTiffBlock(out);
                QVERIFY(!tiff.isEmpty());
                QVERIFY(!tiffHasTag(tiff, 0x8825)); // GPS removed
                QVERIFY(tiff.contains("iPhone 16 Pro"));
            } else {
                const QByteArray tiffBytes = readFile(out);
                QVERIFY(tiffHasTag(tiffBytes, 0x8769));
                QVERIFY(!tiffHasTag(tiffBytes, 0x8825));
                QVERIFY(tiffBytes.contains("iPhone 16 Pro"));
            }
        }

        // 3. Full strip: includeMetadata=false -> no EXIF or GPS anywhere.
        for (Format fmt : {Format::Jpeg, Format::Png, Format::Tiff}) {
            Options opt;
            opt.format = fmt;
            opt.includeMetadata = false;
            opt.includeLocation = true; // ignored when includeMetadata is false
            const QString out = dir.filePath("stripped." + formatExtension(fmt));
            QVERIFY2(exportSingleImage(srcJpg, out, opt, meta, &err), qPrintable(err));
            if (fmt == Format::Jpeg || fmt == Format::Png) {
                QVERIFY(extractExifTiffBlock(out).isEmpty());
            } else {
                const QByteArray tiffBytes = readFile(out);
                QVERIFY(!tiffHasTag(tiffBytes, 0x8769));
                QVERIFY(!tiffHasTag(tiffBytes, 0x8825));
                QVERIFY(!tiffBytes.contains("iPhone 16 Pro"));
            }
        }
    }

    void exportControllerHandlesEditedPhotosVideosAlbumsAndPersistence() {
        using chitra::CacheTier;
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("cache")) && QDir().mkpath(dir.filePath("out")));

        const auto makeImg = [](QColor color, QSize sz) {
            QImage img(sz, QImage::Format_RGB32);
            img.fill(color);
            return img;
        };
        const QByteArray editedJpg = makeJpegWithExif(makeImg(QColor(220, 40, 60), {80, 60}), buildSyntheticExifTiff(1, true));
        const QByteArray origJpg = makeJpegWithExif(makeImg(QColor(40, 60, 220), {100, 70}), buildSyntheticExifTiff(1, true));
        const QByteArray secondJpg = makeJpegWithExif(makeImg(QColor(40, 200, 80), {90, 90}), buildSyntheticExifTiff(1, false));
        const QByteArray videoBytes("fake-mp4-bytes");

        const QString dbPath = dir.filePath("data/catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));

            chitra::LightAsset a1 = lightAsset("p1", 20261209, 1765000000000LL);
            a1.filename = "IMG_001.HEIC";
            a1.originalChecksum = "orig_p1";
            chitra::LightAsset a2 = lightAsset("p2", 20261208, 1764900000000LL);
            a2.filename = "IMG_002.HEIC";
            a2.originalChecksum = "orig_p2";
            chitra::LightAsset v1 = lightAsset("v1", 20261207, 1764800000000LL);
            v1.filename = "CLIP_001.MOV";
            v1.originalChecksum = "orig_v1";
            v1.flags = chitra::FlagVideo;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a1, a2, v1}));
            QVERIFY(execSql(dbPath,
                            "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_p1' WHERE asset_id = 'p1';"
                            "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES ('icloud', 'A1', 'PrimarySync', 'album', 'Vacation');"
                            "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES ('icloud', 'EMPTY', 'PrimarySync', 'album', 'Empty');"
                            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A1', 'p1');"
                            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A1', 'p2');"
                            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A1', 'v1');"));

            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("edit_p1", CacheTier::Display, "jpg", editedJpg).isEmpty());
            QVERIFY(!cache.storeBytes("orig_p1", CacheTier::Original, "jpg", origJpg).isEmpty());
            QVERIFY(!cache.storeBytes("orig_p2", CacheTier::Original, "jpg", secondJpg).isEmpty());
            QVERIFY(!cache.storeBytes("orig_v1", CacheTier::Original, "mov", videoBytes).isEmpty());
        }

        FakeFilePicker picker;
        {
            chitra::Backend backend(backendOptions(dir), &picker);
            QTRY_COMPARE(backend.rowModel()->loadedCount(), 3);
            auto *exp = backend.exporter();
            QVERIFY(exp != nullptr);
            // Defaults: JPEG, metadata & location preserved, combined PDF Fit to photo.
            QCOMPARE(exp->format(), QString("jpeg"));
            QCOMPARE(exp->includeMetadata(), true);
            QCOMPARE(exp->includeLocation(), true);
            QCOMPARE(exp->combinePdf(), true);
            QCOMPARE(exp->pdfPageSize(), QString("fit"));

            // 1. Edited photo exported as PNG uses Display (red 80x60), NOT unedited Original (blue 100x70).
            backend.setFocusedIndex(0);
            exp->openForCurrentOrSelected();
            QVERIFY(exp->asking());
            QCOMPARE(exp->photoCount(), 1);
            QCOMPARE(exp->videoCount(), 0);
            exp->setFormat("png");
            exp->setIncludeLocation(false);
            const QString outPng = dir.filePath("out/IMG_001.png");
            picker.nextSavePath = outPng;
            exp->confirm();
            QVERIFY(!exp->asking());
            QTRY_VERIFY(QFileInfo::exists(outPng));
            QCOMPARE(QImage(outPng).size(), QSize(80, 60));
            QVERIFY(QImage(outPng).pixelColor(40, 30).red() > 190);
            QVERIFY(!tiffHasTag(chitra::exporting::extractExifTiffBlock(outPng), 0x8825)); // GPS stripped

            // 2. Video-only selection auto-selects Original without overwriting saved PNG preference.
            backend.setFocusedIndex(2);
            exp->openForCurrentOrSelected();
            QVERIFY(exp->asking());
            QVERIFY(exp->hasOnlyVideos());
            QCOMPARE(exp->format(), QString("original"));
            const QString outMov = dir.filePath("out/CLIP_001.MOV");
            picker.nextSavePath = outMov;
            exp->confirm();
            QTRY_COMPARE(readFile(outMov), videoBytes);

            // 3. Sidebar album export: mixed 2 photos + 1 video -> combined PDF of 2 pages named Vacation.pdf.
            exp->openForAlbum("icloud", "A1", "Vacation");
            QTRY_VERIFY(exp->asking());
            QCOMPARE(exp->format(), QString("png")); // saved photo format restored!
            QCOMPARE(exp->photoCount(), 2);
            QCOMPARE(exp->videoCount(), 1);
            exp->setFormat("pdf");
            const QString outPdf = dir.filePath("out/Vacation.pdf");
            picker.nextSavePath = outPdf;
            exp->confirm();
            QTRY_VERIFY(QFileInfo::exists(outPdf));
            QCOMPARE(picker.lastSuggestedName, QString("Vacation.pdf"));
            const QByteArray pdfBytes = readFile(outPdf);
            QVERIFY(pdfBytes.startsWith("%PDF-1.4\n"));
            QVERIFY(pdfBytes.contains("/Count 2")); // video skipped, both photos included!

            // 4. Empty album reports notice and doesn't open the dialog.
            backend.clearNotice();
            exp->openForAlbum("icloud", "EMPTY", "Empty");
            QTRY_COMPARE(backend.noticeMessage(), QString("This album has no photos to export."));
            QVERIFY(!exp->asking());
        }

        // 5. Persistence across Backend restart: last chosen format (pdf) and privacy (includeLocation=false) stick.
        {
            chitra::Backend backend(backendOptions(dir), &picker);
            QCOMPARE(backend.exporter()->format(), QString("pdf"));
            QCOMPARE(backend.exporter()->includeLocation(), false);
            QCOMPARE(backend.exporter()->includeMetadata(), true);
        }
    }
};

CHITRA_TEST_CLASS(ExportTests)

#include "chitra_tests_export.moc"
