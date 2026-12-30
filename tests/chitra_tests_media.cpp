// Core tests: media. Run with `chitra_tests MediaTests [testFunction...]`.
#include "chitra_test_support.h"
#include "infopanel.h"
#include "mapcontroller.h"
#include "maptileprovider.h"
#include "previewpreparation.h"
#include "recorder.h"
#include "syncbridge.h"
#include "thumbimageprovider.h"
#include "thumbnailcap.h"

#include <random>
#include <QtEndian>

// What each pin on the map shows, by the names its QML item reads.
static QVector<QVariantMap> mapPins(chitra::MapController &map) {
    const auto *model = qobject_cast<QAbstractItemModel *>(map.pinModel());
    const QHash<int, QByteArray> names = model->roleNames();
    QVector<QVariantMap> pins;
    for (int row = 0; row < model->rowCount(); ++row) {
        QVariantMap pin;
        for (auto it = names.cbegin(); it != names.cend(); ++it)
            pin.insert(QString::fromUtf8(it.value()), model->index(row, 0).data(it.key()));
        pins.push_back(pin);
    }
    return pins;
}

// The bundled map, its labels, and the map with other labels in their place.
static QByteArray bundledBasemap() {
    QFile file(QStringLiteral(":/basemap/world.cbm"));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// Where the header has the offset and length of the label blob.
static qsizetype basemapLabelEntry(const QByteArray &file) { return 9 + uchar(file.at(8)); }

static QByteArray basemapLabels(const QByteArray &file) {
    const char *entry = file.constData() + basemapLabelEntry(file);
    return file.mid(qFromLittleEndian<quint32>(entry), qFromLittleEndian<quint32>(entry + 4));
}

static QByteArray withLabels(QByteArray file, const QByteArray &labels) {
    char *entry = file.data() + basemapLabelEntry(file);
    qToLittleEndian<quint32>(quint32(file.size()), entry);
    qToLittleEndian<quint32>(quint32(labels.size()), entry + 4);
    return file + labels;
}

class MediaTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    void cacheManagerTwoTierLruPinsThumbnails() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        // Budget 250 bytes for Tier 2 (display + originals); Tier 1 thumbs must stay pinned.
        chitra::CacheManager cache(&db, dir.filePath("cache"), 250);

        const QString thumbPath = cache.storeBytes("k_thumb", chitra::CacheTier::Thumb, "jpg", QByteArray(500, 'T'));
        QVERIFY(!thumbPath.isEmpty());
        QVERIFY(QFileInfo::exists(thumbPath));

        const QString orig1 = cache.storeBytes("k_orig1", chitra::CacheTier::Original, "heic", QByteArray(150, 'A'));
        QTest::qWait(15);
        const QString orig2 = cache.storeBytes("k_orig2", chitra::CacheTier::Display, "jpg", QByteArray(150, 'B'));

        QVERIFY(!orig1.isEmpty());
        QVERIFY(!orig2.isEmpty());
        // orig1 was oldest in Tier 2 and exceeded 250 bytes -> evicted from disk & DB.
        QVERIFY(!QFileInfo::exists(orig1));
        QVERIFY(QFileInfo::exists(orig2));
        // Tier 1 thumbnail is untouched despite being 500 bytes (> Tier 2 budget).
        QVERIFY(QFileInfo::exists(thumbPath));
        QCOMPARE(cache.thumbnailsBytes(), 500);
        QCOMPARE(cache.originalsTierBytes(), 150);
    }

    void cacheManagerNeverEvictsJustInsertedLargeOriginal() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 200);

        // Older smaller entry should be evicted, while a just-stored 500-byte original
        // (> 200-byte budget) must never evict itself.
        const QString oldOrig = cache.storeBytes("k_old", chitra::CacheTier::Original, "jpg", QByteArray(100, 'O'));
        QVERIFY(QFileInfo::exists(oldOrig));
        QTest::qWait(15);

        const QString largeOrig = cache.storeBytes("k_large", chitra::CacheTier::Original, "heic", QByteArray(500, 'L'));
        QVERIFY(!largeOrig.isEmpty());
        QVERIFY(!QFileInfo::exists(oldOrig));
        QVERIFY(QFileInfo::exists(largeOrig));
        QCOMPARE(cache.lookupPath("k_large", chitra::CacheTier::Original, false), largeOrig);

        // Registering an existing 500-byte original with enforceBudget=true must also protect itself.
        QTest::qWait(15);
        const QString rel = chitra::CacheManager::shardedRelPath(chitra::CacheTier::Original, "k_reg_large", "heic");
        const QString abs = QDir(dir.filePath("cache")).filePath(rel);
        QVERIFY(QDir().mkpath(QFileInfo(abs).absolutePath()));
        QVERIFY(write(abs, QByteArray(500, 'R')));

        const QString regPath = cache.registerExistingFile("k_reg_large", chitra::CacheTier::Original, rel, true);
        QCOMPARE(regPath, abs);
        QVERIFY(!QFileInfo::exists(largeOrig));
        QVERIFY(QFileInfo::exists(abs));
        QCOMPARE(cache.originalsTierBytes(), 500);
    }

    // Sign Out and Remove deletes a photo while its preview is being made: nothing may stay.
    // The thumbnail cap deletes the file too, but of a photo that stays: it keeps its preview.
    void cachePreviewOfADeletedFileIsTakenBack_data() {
        QTest::addColumn<bool>("photoStays");
        QTest::addColumn<QString>("key");
        QTest::newRow("library-removed") << false << "photo";
        QTest::newRow("thumbnail-evicted") << true << "photo";
        QTest::newRow("thumbnail-without-checksum-evicted") << true << "icloud|photo";
    }

    void cachePreviewOfADeletedFileIsTakenBack() {
        QFETCH(bool, photoStays);
        QFETCH(QString, key);
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 0);
        if (photoStays) {
            chitra::SourceInfo source;
            source.sourceId = "icloud";
            source.kind = "icloud";
            QVERIFY(db.upsertSource(source));
            chitra::LightAsset asset;
            asset.sourceId = source.sourceId;
            asset.assetId = "photo";
            if (!key.contains('|'))
                asset.thumbChecksum = key;
            QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
        }
        const QString photo = QFileInfo(dir.path()).canonicalFilePath() + "/photo.png";
        QVERIFY(writeTestImage(photo, QColor(220, 40, 20), 8000, 8000, QColorSpace::SRgb));
        std::atomic<bool> done{false};
        bool deletedWhileOpen = false;
        std::thread deleter([&] {
            while (!done && !deletedWhileOpen) {
                const auto open = QDir("/proc/self/fd").entryInfoList(QDir::Files | QDir::System | QDir::NoDotAndDotDot);
                deletedWhileOpen = std::any_of(open.cbegin(), open.cend(), [&](const QFileInfo &fd) {
                    return fd.symLinkTarget() == photo;
                }) && QFile::remove(photo);
            }
        });
        const QString preview = cache.ensurePreview(key, photo);
        done = true;
        deleter.join();
        QVERIFY(deletedWhileOpen);
        QCOMPARE(!preview.isEmpty(), photoStays);
        if (photoStays) {
            QVERIFY(QFileInfo::exists(preview));
            return;
        }
        QVERIFY(cache.lookupPath(key, chitra::CacheTier::Preview, false).isEmpty());
        QVERIFY(!QDirIterator(dir.filePath("cache"), QDir::Files, QDirIterator::Subdirectories).hasNext());
    }

    void cachePreviewIsBoundedRecognizableAndRetained() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 0);
        const QString photo = dir.filePath("photo.png");
        QVERIFY(writeTestImage(photo, QColor(220, 40, 20), 1600, 900, QColorSpace::DisplayP3));
        const QString preview = cache.ensurePreview("photo", photo);
        QVERIFY(!preview.isEmpty());
        const QImage pixels(preview);
        QCOMPARE(pixels.width(), 192);
        QCOMPARE(pixels.height(), 108);
        QVERIFY(pixels.pixelColor(96, 54).red() > 180);
        QCOMPARE(cache.lookupPath("photo", chitra::CacheTier::Preview, false), preview);
        QCOMPARE(cache.clearOriginalsTier(), 0);
        QVERIFY(QFileInfo::exists(preview));
        QCOMPARE(cache.originalsTierBytes(), 0);
        QCOMPARE(cache.thumbnailsBytes(), 0);
        QVERIFY(cache.ensurePreview("missing", dir.filePath("missing")).isEmpty());
        QVERIFY(write(preview, "broken"));
        QCOMPARE(cache.ensurePreview("photo", photo), preview);
        QVERIFY(!QImage(preview).isNull());
        const QByteArray jpeg = readFile(preview);
        QVERIFY(write(preview, jpeg.left(16)));
        QVERIFY(QImageReader(preview).canRead()); // header alone is insufficient
        QCOMPARE(cache.ensurePreview("photo", photo), preview);
        QVERIFY(!QImage(preview).isNull());
        const QString panorama = dir.filePath("panorama.png");
        QVERIFY(writeTestImage(panorama, Qt::green, 4000, 40));
        const QImage narrow(cache.ensurePreview("panorama", panorama));
        QCOMPARE(narrow.width(), 192);
        QVERIFY(narrow.height() <= 2);
        const QString source = cache.storeBytes("transient", chitra::CacheTier::PreviewSource, "jpg", readFile(photo));
        QVERIFY(!source.isEmpty());
        QVERIFY(!cache.ensurePreview("transient", source).isEmpty());
        QVERIFY(cache.discardPreviewSource("transient"));
        QVERIFY(!QFileInfo::exists(source));
        QVERIFY(!cache.lookupPath("transient", chitra::CacheTier::Preview, false).isEmpty());
    }

    void missingPreviewEntryRecoversOnPreparation_data() {
        QTest::addColumn<bool>("corrupt");
        QTest::newRow("missing") << false;
        QTest::newRow("corrupt") << true;
    }

    void missingPreviewEntryRecoversOnPreparation() {
        QFETCH(bool, corrupt);
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db"), root = dir.filePath("cache");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::SourceInfo info;
        info.sourceId = "icloud";
        info.kind = "icloud";
        QVERIFY(db.upsertSource(info));
        chitra::LightAsset asset;
        asset.sourceId = "icloud";
        asset.assetId = "photo";
        asset.thumbChecksum = "thumb-photo";
        QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
        chitra::CacheManager cache(&db, root);
        const QString photo = dir.filePath("image.png");
        QVERIFY(writeTestImage(photo, Qt::red, 640, 480));
        const QString thumbnail = cache.storeBytes("thumb-photo", chitra::CacheTier::Thumb, "jpg", readFile(photo));
        const QString preview = cache.ensurePreview("thumb-photo", thumbnail);
        QVERIFY(!preview.isEmpty());
        if (corrupt)
            QVERIFY(write(preview, readFile(preview).left(16)));
        else
            QVERIFY(QFile::remove(preview));
        int networkRequests = 0;
        chitra::ThumbImageProvider provider(&db, &cache,
            [&](const QString &, const QString &, chitra::CacheTier, bool) { ++networkRequests; }, {});
        // The recording counts a corrupt preview as a placeholder, a missing one not.
        const QString recDir = dir.filePath("recording");
        EnvGuard runtime("XDG_RUNTIME_DIR"); // the ring in the test's directory, not the user's
        qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        QVERIFY(chitra::rec::start(recDir, {}));
        const auto stopRecording = qScopeGuard([] { chitra::rec::stop(); });
        const auto response = requestImage(&provider, "preview/icloud|photo", QSize(192, 192));
        QVERIFY(response->errorString().isEmpty());
        // No preview to read (none made yet, here none to make): nothing wrong.
        QVERIFY(requestImage(&provider, "preview/icloud|plain", QSize(192, 192))->errorString().isEmpty());
        chitra::rec::stop();
        QMap<QString, QJsonObject> images;
        for (const QString &name : QDir(recDir).entryList({"*.jsonl"}, QDir::Files)) {
            for (const QByteArray &line : readFile(QDir(recDir).filePath(name)).split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("ev").toString() == "image")
                    images.insert(o.value("asset").toString(), o);
            }
        }
        if (corrupt) {
            QCOMPARE(images.value("icloud|photo").value("placeholder").toBool(), true);
            QCOMPARE(images.value("icloud|photo").value("ok").toBool(), false);
        }
        QVERIFY(!images.contains("icloud|plain")); // nothing to show yet is no image load
        QCOMPARE(networkRequests, 0); // the preview layer never downloads
        QVERIFY(!db.hasCacheEntry("thumb-photo", chitra::CacheTier::Preview));
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        QSignalSpy needed(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        prep.setEnabled(true);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(needed.size(), 0);
        const QImage repaired(preview);
        QVERIFY(!repaired.isNull());
        QVERIFY(repaired.pixelColor(80, 60).red() > 240);
    }

    // Qt leaves the pixel format of a JPEG without a readable header uninitialized.
    void damagedImagesAreRefused() {
        QTemporaryDir dir;
        const QString path = dir.filePath("bad.jpg");
        for (const QByteArray &bytes : {QByteArray("\xFF\xD8\xFF\xE0 not a photo"), QByteArray("\xFF\xD8\xFF\xD9", 4)}) {
            QVERIFY(write(path, bytes));
            for (int i = 0; i < 50; ++i) {
                for (size_t size = 16; size <= 1024; size += 16) { // what the reader gets isn't zero
                    void *used = malloc(size);
                    memset(used, 0x55, size);
                    asm volatile("" : : "r"(used) : "memory"); // or the compiler drops it
                    free(used);
                }
                QVERIFY(chitra::CacheManager::decodeImage(path, {64, 64}).isNull());
            }
        }
    }

    void previewDecodePriorityAndChecksumPathCache() {
        // Previews run ahead of cached full thumbnails and behind viewer display images.
        QVERIFY(chitra::ThumbImageProvider::decodePriority(chitra::CacheTier::Display)
                > chitra::ThumbImageProvider::decodePriority(chitra::CacheTier::Preview));
        QVERIFY(chitra::ThumbImageProvider::decodePriority(chitra::CacheTier::Preview)
                > chitra::ThumbImageProvider::decodePriority(chitra::CacheTier::Thumb));

        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db"), root = dir.filePath("cache");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::SourceInfo info;
        info.sourceId = "icloud";
        info.kind = "icloud";
        QVERIFY(db.upsertSource(info));

        const QString checksum = QStringLiteral("chk+a1/==");
        chitra::CacheManager cache(&db, root);
        const QString redPng = dir.filePath("red.png");
        QVERIFY(writeTestImage(redPng, Qt::red, 320, 240));
        const QString thumbPath = cache.storeBytes(checksum, chitra::CacheTier::Thumb, "jpg", readFile(redPng));
        const QString previewPath = cache.ensurePreview(checksum, thumbPath);
        QVERIFY(!previewPath.isEmpty());

        // Seed a second asset without a checksum to verify fallback to composite-key previews.
        chitra::LightAsset noChk;
        noChk.sourceId = "icloud";
        noChk.assetId = "nochk";
        QVERIFY(fixtures::seedAssets(db, "icloud", {noChk}));
        const QString bluePng = dir.filePath("blue.png");
        QVERIFY(writeTestImage(bluePng, Qt::blue, 320, 240));
        const QString blueThumb = cache.storeBytes("icloud|nochk", chitra::CacheTier::Thumb, "jpg", readFile(bluePng));
        QVERIFY(!cache.ensurePreview("icloud|nochk", blueThumb).isEmpty());

        chitra::ThumbImageProvider provider(&db, &cache, {}, {});

        // 1. Nested thumbUrl in ?r= resolves straight from the preview cache without an assets row.
        const QString nestedThumbUrl = QStringLiteral("image://chitra/thumb/icloud%7Ca1?r=%1")
                                           .arg(QString::fromUtf8(QUrl::toPercentEncoding(checksum)));
        const QString qmlPreviewId = QStringLiteral("preview/icloud%7Ca1?r=%1&v=0")
                                         .arg(QString::fromUtf8(QUrl::toPercentEncoding(nestedThumbUrl)));
        {
            const auto resp = requestImage(&provider, qmlPreviewId, QSize(160, 160));
            QVERIFY(resp->errorString().isEmpty());
            std::unique_ptr<QQuickTextureFactory> tex(resp->textureFactory());
            QVERIFY(tex != nullptr);
            const QImage img = tex->image();
            QVERIFY(img.width() > 1 && img.height() > 1);
            QVERIFY(img.pixelColor(img.width() / 2, img.height() / 2).red() > 240);
        }

        // 2. Removing the cache_entries row proves both the nested URL and direct ?r=<checksum>
        // forms hit m_previewPaths without re-querying SQLite.
        const QString rel = db.lookupCacheRelPath(checksum, chitra::CacheTier::Preview);
        QVERIFY(!rel.isEmpty());
        QVERIFY(db.removeCacheEntry(checksum, chitra::CacheTier::Preview, rel));
        const QString directPreviewId = QStringLiteral("preview/icloud%7Ca1?r=%1")
                                            .arg(QString::fromUtf8(QUrl::toPercentEncoding(checksum)));
        for (const QString &urlId : {qmlPreviewId, directPreviewId}) {
            const auto resp = requestImage(&provider, urlId, QSize(96, 96));
            QVERIFY(resp->errorString().isEmpty());
            std::unique_ptr<QQuickTextureFactory> tex(resp->textureFactory());
            QVERIFY(tex != nullptr);
            const QImage img = tex->image();
            QVERIFY(img.width() > 1 && img.height() > 1);
            QVERIFY(img.pixelColor(img.width() / 2, img.height() / 2).red() > 240);
        }

        // 3. Corrupting the preview file on disk evicts m_previewPaths and returns the 1x1 sentinel.
        QVERIFY(write(previewPath, readFile(previewPath).left(12)));
        {
            const auto resp = requestImage(&provider, qmlPreviewId, QSize(128, 128));
            QVERIFY(resp->errorString().isEmpty());
            std::unique_ptr<QQuickTextureFactory> tex(resp->textureFactory());
            QVERIFY(tex != nullptr);
            const QImage img = tex->image();
            QCOMPARE(img.size(), QSize(1, 1));
            QCOMPARE(img.pixelColor(0, 0).alpha(), 0);
        }

        // 4. Assets with ?r=0 (empty thumbChecksum) still fall back to getAsset() + composite key.
        const QString noChkId = QStringLiteral("preview/icloud%7Cnochk?r=%1&v=0")
                                    .arg(QString::fromUtf8(QUrl::toPercentEncoding(
                                        QStringLiteral("image://chitra/thumb/icloud%7Cnochk?r=0"))));
        {
            const auto resp = requestImage(&provider, noChkId, QSize(160, 160));
            QVERIFY(resp->errorString().isEmpty());
            std::unique_ptr<QQuickTextureFactory> tex(resp->textureFactory());
            QVERIFY(tex != nullptr);
            const QImage img = tex->image();
            QVERIFY(img.width() > 1 && img.height() > 1);
            QVERIFY(img.pixelColor(img.width() / 2, img.height() / 2).blue() > 240);
        }
    }

    void cacheManagerConvertsDisplayP3ToSrgb() {
        QTemporaryDir dir;
        const QString p3File = dir.filePath("p3.png");
        QVERIFY(writeTestImage(p3File, QColor(220, 40, 20), 64, 48, QColorSpace::DisplayP3));

        const QImage decoded = chitra::CacheManager::decodeImage(p3File, QSize(32, 32));
        QVERIFY(!decoded.isNull());
        QCOMPARE(decoded.colorSpace(), QColorSpace(QColorSpace::SRgb));
    }

    // F1.2: the viewer's read-ahead decides from the header whether a neighbour fits beside
    // the photo on screen, so the estimate must match the decoded image, whatever its shape,
    // EXIF rotation, scaling and aspect mode.
    void cacheManagerEstimatesTheBytesItDecodes() {
        QTemporaryDir dir;
        QList<QString> files;
        for (const QSize &size : {QSize(400, 300), QSize(300, 400), QSize(120, 90)}) {
            const QString png = dir.filePath(QStringLiteral("%1x%2.png").arg(size.width()).arg(size.height()));
            QVERIFY(writeTestImage(png, QColor(40, 120, 200), size.width(), size.height()));
            files << png;
        }
        QByteArray jpeg;
        {
            QBuffer buf(&jpeg);
            QVERIFY(buf.open(QIODevice::WriteOnly));
            QVERIFY(zoomPattern(400, 240).save(&buf, "JPEG", 90));
        }
        for (int exif : {1, 6, 8}) {
            const QString path = dir.filePath(QStringLiteral("o%1.jpg").arg(exif));
            QVERIFY(write(path, jpegWithExifOrientation(jpeg, exif)));
            files << path;
        }
        for (const QString &file : std::as_const(files)) {
            for (const QSize &target : {QSize(), QSize(200, 200), QSize(250, 100), QSize(1000, 1000)}) {
                for (Qt::AspectRatioMode mode : {Qt::KeepAspectRatioByExpanding, Qt::KeepAspectRatio}) {
                    const QImage img = chitra::CacheManager::decodeImage(file, target, mode);
                    QVERIFY(!img.isNull());
                    QVERIFY2(chitra::CacheManager::decodedBytes(file, target, mode) == img.sizeInBytes(),
                             qPrintable(QStringLiteral("%1 at %2x%3, mode %4")
                                            .arg(QFileInfo(file).fileName())
                                            .arg(target.width())
                                            .arg(target.height())
                                            .arg(int(mode))));
                }
            }
        }
        QCOMPARE(chitra::CacheManager::decodedBytes(dir.filePath("missing.png"), QSize(200, 200)), qint64(-1));
    }

    void cacheManagerDecodesAWebPOriginal() {
        // WebP photos sync as photos (#275); the viewer and exports decode them through this path.
        // qt6-imageformats is a runtime dependency, so the plugin must exist.
        QTemporaryDir dir;
        QImage src(64, 48, QImage::Format_RGB32);
        src.fill(QColor(20, 40, 220));
        for (int y = 0; y < 24; ++y)
            for (int x = 0; x < 32; ++x)
                src.setPixelColor(x, y, QColor(220, 30, 30));
        const QString file = dir.filePath("photo.webp");
        QVERIFY(src.save(file, "WEBP", 100)); // quality 100 is lossless
        const QImage decoded = chitra::CacheManager::decodeImage(file);
        QCOMPARE(decoded.size(), src.size());
        QCOMPARE(decoded.pixelColor(8, 8), QColor(220, 30, 30));
        QCOMPARE(decoded.pixelColor(56, 40), QColor(20, 40, 220));
    }

    // F1.18: a slideshow holds idle off through the portal while it runs, and lets go on every
    // way out: stopped, the viewer closed under it, stopped before the portal answered, the
    // app quitting. A portal that crashes leaves nothing to release; without one the
    // slideshow runs anyway. It steps the viewer, shows a video's still without its clip, and
    // ends on the last photo shown.
    void slideshowHoldsOffIdleAndReleasesItOnEveryExit() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString photo = dir.filePath("photo.png");
        const QString clip = dir.filePath("clip.mp4");
        QVERIFY(writeTestImage(photo, Qt::red));
        QVERIFY(write(clip, "fake-mp4"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo icloud{"icloud", "icloud", "iCloud Photos", "{}", 0, 0};
            QVERIFY(db.upsertSource(icloud));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 4; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = i == 3 ? QString("vid") : QString("p%1").arg(i);
                a.filename = a.assetId + (i == 3 ? ".mp4" : ".png");
                a.captureEpochMs = 1760000010000LL - i * 1000;
                a.localDay = 20251009;
                a.flags = i == 3 ? chitra::FlagVideo : chitra::FlagNone;
                files.insert(a.assetId, i == 3 ? clip : photo);
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, files));
        }
        chitra::Backend::Options opts = backendOptions(dir);
        opts.portalService = service;
        FakePortal portal(service);
        QVERIFY(portal.start());
        {
            chitra::Backend backend(opts);
            QTRY_COMPARE(backend.totalCount(), 4);

            // From the grid: at the focused photo, without a step in history.
            backend.setFocusedIndex(1);
            const bool couldGoBack = backend.canGoBack();
            backend.startSlideshow();
            QVERIFY(backend.slideshowRunning());
            QVERIFY(backend.viewerOpen());
            QCOMPARE(backend.viewerAsset().value("compositeKey").toString(), QString("icloud|p1"));
            QCOMPARE(backend.canGoBack(), couldGoBack);
            QTRY_VERIFY(backend.idleInhibited());
            QCOMPARE(portal.inhibits().size(), 1);
            const QDBusMessage inhibit = portal.inhibits().at(0);
            QCOMPARE(inhibit.member(), QString("Inhibit"));
            QCOMPARE(inhibit.arguments().value(1).toUInt(), 8u); // idle
            QVERIFY(!qdbus_cast<QVariantMap>(inhibit.arguments().value(2)).value("reason").toString().isEmpty());
            QCOMPARE(backend.viewerAssetAt(3).value("compositeKey").toString(), QString("icloud|vid"));
            QVERIFY(backend.viewerAssetAt(4).isEmpty());

            // The slideshow steps the viewer; a video shows its still, with no clip to play.
            backend.stepViewer(2);
            QCOMPARE(backend.viewerAsset().value("compositeKey").toString(), QString("icloud|vid"));
            QVERIFY(backend.viewerMediaUrl().isEmpty());
            backend.stopSlideshow();
            QVERIFY(!backend.slideshowRunning());
            QVERIFY(!backend.viewerOpen());
            QCOMPARE(backend.focusedIndex(), 3);
            QCOMPARE(backend.canGoBack(), couldGoBack);
            QTRY_COMPARE(portal.closed().size(), 1);
            QCOMPARE(portal.closed().at(0), FakePortal::requestPath(inhibit));
            QVERIFY(!backend.idleInhibited());

            // From the viewer: it stays open after, and the video's clip comes back.
            backend.openViewer(3);
            QTRY_VERIFY(!backend.viewerMediaUrl().isEmpty());
            backend.startSlideshow();
            QVERIFY(backend.viewerMediaUrl().isEmpty());
            QTRY_VERIFY(backend.idleInhibited());
            backend.stopSlideshow();
            QVERIFY(backend.viewerOpen());
            QTRY_VERIFY(!backend.viewerMediaUrl().isEmpty());
            QTRY_COMPARE(portal.closed().size(), 2);

            // Whatever closes the viewer ends the slideshow in it.
            backend.startSlideshow();
            QTRY_VERIFY(backend.idleInhibited());
            backend.closeViewer();
            QVERIFY(!backend.slideshowRunning());
            QTRY_COMPARE(portal.closed().size(), 3);

            // Stopped before the portal answered: what it grants is released when it arrives.
            portal.holdInhibit = true;
            backend.startSlideshow();
            QTRY_COMPARE(portal.heldInhibits(), 1);
            backend.stopSlideshow();
            portal.answerHeldInhibits();
            QTRY_COMPARE(portal.closed().size(), 4);
            QCOMPARE(portal.closed().last(), FakePortal::requestPath(portal.inhibits().last()));
            QVERIFY(!backend.idleInhibited());
            portal.holdInhibit = false;

            // The portal crashes mid-slideshow: its inhibition went with it, nothing hangs.
            backend.startSlideshow();
            QTRY_VERIFY(backend.idleInhibited());
            portal.stop();
            QTRY_VERIFY(!backend.idleInhibited());
            QVERIFY(backend.slideshowRunning());
            backend.stopSlideshow();

            // No portal: the slideshow runs all the same.
            backend.startSlideshow();
            QVERIFY(backend.slideshowRunning());
            QVERIFY(backend.viewerOpen());
            backend.stopSlideshow();
            QVERIFY(!backend.viewerOpen());
            // The portal registers on a connection of its own. The bus answers the app's in
            // order, so after this round trip it has refused the request above: the portal
            // that starts next can't be the one to get it (#383).
            QVERIFY(!QDBusConnection::sessionBus().interface()->isServiceRegistered(service));

            // Quitting mid-slideshow lets go too.
            QVERIFY(portal.start());
            backend.startSlideshow();
            QTRY_VERIFY(backend.idleInhibited());
            QCOMPARE(portal.closed().size(), 4);
        }
        QTRY_COMPARE(portal.closed().size(), 5);
        QCOMPARE(portal.closed().last(), FakePortal::requestPath(portal.inhibits().last()));
        QCOMPARE(portal.inhibits().size(), 6);
    }

    // F1.18: every rule of the slideshow (what is shown, what is next, whether it is ready) is
    // one function of its state and an event (slideshow.mjs), driven here directly by the
    // scenarios in slideshow_scenarios.mjs.
    void slideshowDecidesEachEventFromItsState() {
        QJSEngine engine;
        const QJSValue logic = engine.importModule(QStringLiteral(":/slideshow.mjs"));
        QVERIFY2(!logic.isError(), qPrintable(logic.toString()));
        const QJSValue scenarios = engine.importModule(sourcePath("tests/slideshow_scenarios.mjs"));
        QVERIFY2(!scenarios.isError(), qPrintable(scenarios.toString()));
        const QJSValue run = scenarios.property("run");
        QVERIFY(run.isCallable());
        const QJSValue problems = run.call({logic});
        QVERIFY2(!problems.isError(), qPrintable(problems.toString()));
        QStringList failures;
        for (int i = 0; i < problems.property("length").toInt(); ++i)
            failures << problems.property(i).toString();
        QVERIFY2(failures.isEmpty(), qPrintable(failures.join('\n')));
    }

    // #325 review: two images of the same photo share its download (the viewer's and a
    // slideshow's, a grid tile's and a copy's). One no longer shown cancels it only when
    // nothing else waits for it.
    void aCancelledImageLeavesASharedDownloadRunning() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "far";
            a.filename = "far.jpg";
            a.captureEpochMs = 1760000010000LL;
            a.localDay = 20251009;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a}));
        }
        const QString log = dir.filePath("commands.log");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd in ('fetch_assets', 'cancel_fetches'):\n"
            "        with open('") + log.toUtf8() + QByteArray("', 'a') as f:\n"
            "            f.write(cmd + ' ' + msg.get('tier', '') + '\\n')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        const auto logged = [&] {
            QFile f(log);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts)
                                               : QStringList();
        };

        std::unique_ptr<QQuickImageResponse> viewer(provider->requestImageResponse("display/icloud%7Cfar?r=0", QSize(64, 64)));
        std::unique_ptr<QQuickImageResponse> slideshow(provider->requestImageResponse("display/icloud%7Cfar?r=0", QSize(64, 64)));
        QTRY_VERIFY(logged().contains("fetch_assets display"));
        slideshow->cancel();
        QCoreApplication::processEvents(); // the cancellation reaches the backend
        QTest::qWait(50);
        QVERIFY2(!logged().contains("cancel_fetches display"), qPrintable(logged().join(", ")));
        viewer->cancel(); // the last one: the download stops
        QTRY_VERIFY2(logged().contains("cancel_fetches display"), qPrintable(logged().join(", ")));
        QCOMPARE(logged().count("cancel_fetches display"), 1);

        // A response deleted without being cancelled waits for nothing: cancelling the one
        // left still stops the download.
        std::unique_ptr<QQuickImageResponse> gone(provider->requestImageResponse("display/icloud%7Cfar?r=0", QSize(64, 64)));
        std::unique_ptr<QQuickImageResponse> kept(provider->requestImageResponse("display/icloud%7Cfar?r=0", QSize(64, 64)));
        QTRY_COMPARE(logged().count("fetch_assets display"), 2);
        gone.reset();
        kept->cancel();
        QTRY_VERIFY2(logged().count("cancel_fetches display") == 2, qPrintable(logged().join(", ")));
    }

    // F1.18 (#325 review): on Places, Shift+S does nothing on the map itself; from a photo
    // opened there it plays that place's list, in its order, wrapping round.
    void slideshowPlaysAPlacesListButNotTheMap() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString photo = dir.filePath("photo.png");
        QVERIFY(writeTestImage(photo, Qt::red));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (int i = 0; i < 3; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("p%1").arg(i);
                a.filename = a.assetId + ".png";
                a.captureEpochMs = 1760000010000LL - i * 1000;
                a.localDay = 20251009;
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, {{"p0", photo}, {"p1", photo}, {"p2", photo}}));
        }
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 3);
        const auto keyAt = [&](int i) { return backend.viewerAssetAt(i).value("compositeKey").toString(); };
        const auto viewerKey = [&] { return backend.viewerAsset().value("compositeKey").toString(); };

        backend.openMap();
        QCOMPARE(backend.activeView(), QString("map"));
        backend.startSlideshow();
        QVERIFY(!backend.slideshowRunning());
        QVERIFY(!backend.viewerOpen());

        backend.openViewerForKeys({"icloud|p2", "icloud|p0", "icloud|p1"}, 0);
        QCOMPARE(backend.viewerTotalCount(), 3);
        QCOMPARE(QStringList({keyAt(0), keyAt(1), keyAt(2)}), QStringList({"icloud|p2", "icloud|p0", "icloud|p1"}));
        QVERIFY(backend.viewerAssetAt(3).isEmpty());
        QVERIFY(backend.viewerAssetAt(-1).isEmpty());
        backend.startSlideshow();
        QVERIFY(backend.slideshowRunning());
        // The steps the slideshow takes: on through the list, then back round to its start.
        backend.stepViewer(1);
        QCOMPARE(viewerKey(), QString("icloud|p0"));
        backend.stepViewer(1);
        QCOMPARE(viewerKey(), QString("icloud|p1"));
        backend.stepViewer(-2);
        QCOMPARE(viewerKey(), QString("icloud|p2"));
        backend.stopSlideshow();
        QVERIFY(!backend.slideshowRunning());
        QVERIFY(backend.viewerOpen()); // it was open before: it stays, on the last photo
        QCOMPARE(viewerKey(), QString("icloud|p2"));
        QCOMPARE(backend.viewerTotalCount(), 3);
    }

    // #325 review: a slideshow ends with the viewer it runs in, also when a sync empties the
    // view and the viewer closes on its own; and a clip that finishes downloading after the
    // slideshow started (asked for by the viewer before it) isn't played behind it.
    void slideshowEndsWithItsViewAndIgnoresALateClip() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString photo = dir.filePath("photo.png");
        QVERIFY(writeTestImage(photo, Qt::red));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset vid;
            vid.sourceId = "icloud";
            vid.assetId = "vid";
            vid.filename = "vid.mov";
            vid.captureEpochMs = 1760000010000LL;
            vid.localDay = 20251009;
            vid.flags = chitra::FlagVideo;
            chitra::LightAsset still = vid;
            still.assetId = "p0";
            still.filename = "p0.png";
            still.captureEpochMs -= 1000;
            still.flags = chitra::FlagNone;
            QVERIFY(fixtures::seedAssets(db, "icloud", {vid, still}, {{"p0", photo}}));
        }
        // Acts on lines appended to a control file: "clip" lands vid's video, "batch" says
        // the catalog changed, "mark N" reports N synced (a marker that the lines before it
        // were handled).
        const QString control = dir.filePath("control");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(control, ""));
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys, threading, time\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "control = Path(__file__).with_name('control')\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "def act(cmd, arg=''):\n"
            "    if cmd == 'clip':\n"
            "        rel = 'video/00/00/vid.mov'\n"
            "        (cache_dir / rel).parent.mkdir(parents=True, exist_ok=True)\n"
            "        (cache_dir / rel).write_bytes(b'late-clip')\n"
            "        emit({'event': 'asset_ready', 'asset_id': 'vid', 'tier': 'video', 'cache_key': 'icloud|vid', 'rel_path': rel})\n"
            "    elif cmd == 'batch':\n"
            "        emit({'event': 'catalog_batch', 'inserted': 0, 'updated': 0, 'deleted': 2})\n"
            "    elif cmd == 'mark':\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': int(arg), 'total': int(arg)})\n"
            "def follow():\n"
            "    with control.open() as f:\n"
            "        while True:\n"
            "            line = f.readline()\n"
            "            if line:\n"
            "                act(*line.split())\n"
            "            else:\n"
            "                time.sleep(0.01)\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        threading.Thread(target=follow, daemon=True).start()\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto sidecar = [&](const QByteArray &line) {
            QFile f(control);
            return f.open(QIODevice::WriteOnly | QIODevice::Append) && f.write(line + '\n') == line.size() + 1;
        };
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_COMPARE(backend.totalCount(), 2);

        // The viewer asks for the video's clip; a slideshow starts before it lands.
        backend.openViewer(0);
        QCOMPARE(backend.viewerAsset().value("compositeKey").toString(), QString("icloud|vid"));
        QTRY_VERIFY(backend.viewerMediaLoading());
        backend.startSlideshow();
        QVERIFY(backend.slideshowRunning());
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(sidecar("clip") && sidecar("mark 7"));
        QTRY_COMPARE(backend.syncSynced(), 7);
        QVERIFY(backend.viewerMediaUrl().isEmpty());
        QVERIFY(backend.slideshowRunning());
        backend.stopSlideshow();
        QVERIFY(backend.viewerOpen());
        backend.closeViewer();

        // From the grid; then a sync removes every photo in the view.
        backend.startSlideshow();
        QVERIFY(backend.slideshowRunning() && backend.viewerOpen());
        QVERIFY(execSql(dir.filePath("data/catalog.db"), "UPDATE assets SET is_deleted = 1;"));
        QVERIFY(sidecar("batch"));
        QTRY_COMPARE(backend.totalCount(), 0);
        QTRY_VERIFY(!backend.viewerOpen());
        QVERIFY(!backend.slideshowRunning());
    }

    // F0.8c / Q14: with a cap, the newest thumbnails stay and the oldest go first; the
    // newest year always stays; only Tier 1 files under thumbs/ are ever removed, and
    // no catalog row changes.
    void thumbnailCapEvictsOldestFirstAndKeepsTheNewestYear() {
        QTemporaryDir dir;
        const QString dataDir = dir.filePath("data"), cacheDir = dir.filePath("cache");
        const auto paths = seedCapLibrary(dataDir, cacheDir);
        QCOMPARE(paths.size(), 24);
        const QString dbPath = QDir(dataDir).filePath("catalog.db");
        const QStringList catalogBefore{QString::number(catalogRows(dbPath, "assets")),
                                        QString::number(catalogRows(dbPath, "masters")),
                                        QString::number(catalogRows(dbPath, "sources"))};

        const auto usage = chitra::ThumbnailCap::measure(dbPath);
        QVERIFY(usage.ok);
        QCOMPARE(usage.thumbFiles, 22);
        QCOMPARE(usage.thumbBytes, qint64(22000));
        QCOMPARE(usage.originalsBytes, qint64(10000));

        // Fits: nothing is scanned or removed.
        auto fits = chitra::ThumbnailCap::enforce(dbPath, cacheDir, 22000);
        QVERIFY(!fits.ran);
        QCOMPARE(fits.evicted, 0);

        // 12000 B cap -> down to 10800 B newest-first: 2026 and 2025 fit (10000 B), 2024, 2023
        // and the orphan go. The "evil" row is over the line too, but points outside thumbs/.
        auto capped = chitra::ThumbnailCap::enforce(dbPath, cacheDir, 12000);
        QVERIFY2(capped.error.isEmpty(), qPrintable(capped.error));
        QVERIFY(capped.ran);
        QCOMPARE(capped.evicted, 11);
        QCOMPARE(capped.evictedBytes, qint64(11000));
        QCOMPARE(capped.keptSinceDay, 20250301);
        for (int year : {2026, 2025})
            for (int d = 1; d <= 5; ++d)
                QVERIFY2(QFileInfo::exists(paths.value(QString("a%1-%2").arg(year).arg(d))), qPrintable(QString::number(year)));
        for (int year : {2024, 2023})
            for (int d = 1; d <= 5; ++d)
                QVERIFY2(!QFileInfo::exists(paths.value(QString("a%1-%2").arg(year).arg(d))), qPrintable(QString::number(year)));
        QVERIFY(!QFileInfo::exists(paths.value("orphan")));
        QVERIFY(QFileInfo::exists(paths.value("display")));
        QVERIFY(QFileInfo::exists(paths.value("original")));
        auto after = chitra::ThumbnailCap::measure(dbPath);
        QCOMPARE(after.thumbFiles, 11); // 10 kept + the evil row, left alone
        QCOMPARE(after.originalsBytes, qint64(10000));
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, cacheDir);
            QVERIFY(cache.lookupPath("t-a2023-1", chitra::CacheTier::Thumb, false).isEmpty());
            QVERIFY(!cache.lookupPath("t-a2025-1", chitra::CacheTier::Thumb, false).isEmpty());
            QVERIFY(!cache.lookupPath("icloud|a2023-1", chitra::CacheTier::Display, false).isEmpty());
            QVERIFY(!cache.lookupPath("o-a2023-1", chitra::CacheTier::Original, false).isEmpty());
            QVERIFY(db.hasCacheEntry("t-evil", chitra::CacheTier::Thumb));
        }

        // A cap smaller than the newest year still keeps all of it.
        auto tiny = chitra::ThumbnailCap::enforce(dbPath, cacheDir, 2000);
        QVERIFY(tiny.ran);
        QCOMPARE(tiny.evicted, 5);
        QCOMPARE(tiny.keptSinceDay, 20260301);
        for (int d = 1; d <= 5; ++d) {
            QVERIFY(QFileInfo::exists(paths.value(QString("a2026-%1").arg(d))));
            QVERIFY(!QFileInfo::exists(paths.value(QString("a2025-%1").arg(d))));
        }
        QVERIFY(QFileInfo::exists(paths.value("original")));
        QCOMPARE((QStringList{QString::number(catalogRows(dbPath, "assets")),
                              QString::number(catalogRows(dbPath, "masters")),
                              QString::number(catalogRows(dbPath, "sources"))}),
                 catalogBefore);
    }

    // #678: a photo and its edited duplicate share a master in iCloud, and look different.
    void anEditedPhotoHasAThumbnailOfItsOwn() {
        using chitra::CacheTier;
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db"), root = dir.filePath("cache");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        QVERIFY(execSql(dbPath, "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud');"
                                "INSERT INTO masters (source_id, master_id, filename, thumb_checksum) VALUES ('icloud', 'm', 'A.JPG', 'taken');"
                                "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, has_adjustments, "
                                " edited_checksum, edited_thumb_checksum) VALUES"
                                " ('icloud', 'plain', 'PrimarySync', 'm', 1765000000000, 20261209, 0, 'taken-medium', ''),"
                                " ('icloud', 'edit', 'PrimarySync', 'm', 1765000000000, 20261209, 1, 'edited-medium', 'edited');"));
        QCOMPARE(db.getAsset("icloud", "plain")->thumbChecksum, QString("taken"));
        QCOMPARE(db.getAsset("icloud", "edit")->thumbChecksum, QString("edited"));
        QVERIFY(db.thumbnailInUse("taken") && db.thumbnailInUse("edited") && !db.thumbnailInUse("other"));

        chitra::CacheManager cache(&db, root);
        const auto store = [&](const QString &key, const QColor &color) {
            const QString png = dir.filePath(key + ".png");
            return writeTestImage(png, color, 320, 240) && !cache.storeBytes(key, CacheTier::Thumb, "jpg", readFile(png)).isEmpty();
        };
        QVERIFY(store("taken", Qt::blue));
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        QStringList asked;
        connect(&prep, &chitra::PreviewPreparation::thumbnailsNeeded, &prep, [&](const QString &source, const QStringList &ids) {
            asked += ids;
            for (const QString &id : ids)
                QMetaObject::invokeMethod(&prep, [&prep, source, id] { prep.assetFailed(source, id, CacheTier::PreviewSource); }, Qt::QueuedConnection);
        });
        prep.setEnabled(true);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(asked, QStringList{"edit"}); // the picture as taken isn't its preview
        QVERIFY(db.hasCacheEntry("taken", CacheTier::Preview));

        // The cap knows how new the photo of each is: none of the newest year goes.
        QVERIFY(store("edited", Qt::red));
        const auto capped = chitra::ThumbnailCap::enforce(dbPath, root, 1);
        QVERIFY2(capped.ran && capped.error.isEmpty(), qPrintable(capped.error));
        QCOMPARE(capped.evicted, 0);
    }

    // The viewer waits for the edited picture, also when the original is here.
    void theOriginalOfAnEditedPhotoIsNotShownInItsPlace() {
        using chitra::CacheTier;
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud');"
                        "INSERT INTO masters (source_id, master_id, filename, original_checksum) VALUES ('icloud', 'm', 'A.JPG', 'orig');"
                        "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, has_adjustments, edited_checksum)"
                        " VALUES ('icloud', 'plain', 'PrimarySync', 'm', 1765000000000, 20261209, 0, 'medium'),"
                        " ('icloud', 'edit', 'PrimarySync', 'm', 1765000000000, 20261209, 1, 'edited');"));
        chitra::CacheManager cache(&db, dir.filePath("cache"));
        const QString png = dir.filePath("o.png");
        QVERIFY(writeTestImage(png, Qt::blue, 32, 24));
        QVERIFY(!cache.storeBytes("orig", CacheTier::Original, "png", readFile(png)).isEmpty());
        QStringList fetched;
        chitra::ThumbImageProvider provider(&db, &cache, [&](const QString &, const QString &asset, CacheTier tier, bool) {
            fetched << asset + ' ' + chitra::cacheTierName(tier);
        }, {});
        const std::unique_ptr<QQuickImageResponse> edit(provider.requestImageResponse("display/icloud%7Cedit?r=0", QSize(32, 24)));
        QTRY_COMPARE(fetched, QStringList{"edit display"});
        const auto plain = requestImage(&provider, "display/icloud%7Cplain?r=0", QSize(32, 24));
        QVERIFY(plain->errorString().isEmpty());
        QCOMPARE(fetched, QStringList{"edit display"});
    }

    void thumbnailCapPreservesRecognizablePreview() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache");
        const auto paths = seedCapLibrary(data, root);
        QVERIFY(writeTestImage(paths.value("a2023-1"), Qt::red, 640, 480));
        const auto result = chitra::ThumbnailCap::enforce(QDir(data).filePath("catalog.db"), root, 12000);
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QVERIFY(!QFileInfo::exists(paths.value("a2023-1")));
        chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, root);
        const QImage preview(cache.lookupPath("t-a2023-1", chitra::CacheTier::Preview, false));
        QVERIFY(!preview.isNull());
        QCOMPARE(preview.size(), QSize(192, 144));
        QVERIFY(preview.pixelColor(80, 60).red() > 240);
        QVERIFY(QFileInfo::exists(paths.value("original")));
    }

    void previewPreparationReadsOnlyTheNextBatch() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
        }
        // No ANALYZE statistics, as in the app. Capture times run against insertion order.
        QVERIFY(execSql(dbPath,
            "BEGIN; INSERT INTO sources(source_id,kind,label) VALUES('icloud','icloud','Fixture');"
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i+1 FROM n WHERE i < 4999) "
            "INSERT INTO masters(source_id,master_id,thumb_checksum) SELECT 'icloud',printf('%04d',i),printf('t%04d',i) FROM n;"
            "INSERT INTO assets(source_id,asset_id,master_id,capture_epoch_ms) "
            "SELECT source_id,master_id,master_id,master_id FROM masters ORDER BY master_id; COMMIT;"));

        PageReadCounter pages;
        chitra::PreviewPreparation prep(dbPath, dir.filePath("cache"));
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        prep.setEnabled(true);
        for (int batch = 0; batch < 2; ++batch) {
            QTRY_COMPARE(requests.size(), batch + 1);
            const qint64 read = pages.take();
            // A few hundred pages for 16 photos; reading the other 5000 takes tens of thousands.
            QVERIFY2(read < 2000, qPrintable(QString("batch %1 read %2 pages").arg(batch).arg(read)));
            QStringList expected;
            for (int i = batch * 16; i < batch * 16 + 16; ++i)
                expected << QString::asprintf("%04d", i);
            QCOMPARE(requests[batch][1].toStringList(), expected);
            for (const QString &id : expected)
                prep.assetFailed("icloud", id, chitra::CacheTier::PreviewSource);
        }
    }

    void previewPreparationBackfillsInBoundedBatchesAndRecovers() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache");
        const auto paths = seedCapLibrary(data, root);
        QVERIFY(writeTestImage(paths.value("a2026-1"), Qt::green, 800, 600));
        const QString dbPath = QDir(data).filePath("catalog.db");
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(requests.size(), 1);
        const QStringList first = requests[0][1].toStringList();
        QCOMPARE(first.size(), 16);
        QVERIFY(!first.contains("a2026-1")); // reused the cached pixels
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, root);
        QVERIFY(!cache.lookupPath("t-a2026-1", chitra::CacheTier::Preview, false).isEmpty());
        prep.setEnabled(false);
        const QString photo = dir.filePath("download.png");
        QVERIFY(writeTestImage(photo, Qt::red, 640, 480));
        for (int i = 0; i < first.size(); ++i) {
            if (i == 0)
                prep.assetFailed("icloud", first[i], chitra::CacheTier::PreviewSource);
            else if (i == 1)
                prep.cancelled({first[i]});
            else
                prep.assetReady("icloud", first[i], chitra::CacheTier::PreviewSource,
                    cache.storeBytes("t-" + first[i], chitra::CacheTier::PreviewSource, "jpg", readFile(photo)));
        }
        QTRY_VERIFY(!cache.lookupPath("t-" + first.last(), chitra::CacheTier::Preview, false).isEmpty());
        QCOMPARE(requests.size(), 1); // suspended: no subsequent batch
        prep.setEnabled(true);
        QTRY_COMPARE(requests.size(), 2);
        const QStringList second = requests[1][1].toStringList();
        QVERIFY(second.size() <= 16);
        QVERIFY(!second.contains(first[0])); // no automatic retries within a pass
        QVERIFY(!second.contains(first[1]));
        for (const QString &id : second)
            prep.assetReady("icloud", id, chitra::CacheTier::PreviewSource,
                cache.storeBytes("t-" + id, chitra::CacheTier::PreviewSource, "jpg", readFile(photo)));
        QTRY_COMPARE(finished.size(), 1);
        prep.refresh();
        QTRY_COMPARE(requests.size(), 3);
        const QStringList retry = requests[2][1].toStringList();
        QVERIFY(retry.contains(first[0]));
        QVERIFY(retry.contains(first[1]));
        for (const QString &id : retry)
            prep.assetFailed("icloud", id, chitra::CacheTier::PreviewSource);
        QTRY_COMPARE(finished.size(), 2);
    }

    // #638: every sync asked again for the previews of videos iCloud has no picture of.
    void previewPreparationAsksOnlyForWhatICloudHas() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache"), dbPath = QDir(data).filePath("catalog.db");
        QVERIFY(QDir().mkpath(data));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        const auto seed = [&db](const QString &source, const QStringList &ids) {
            QVector<chitra::LightAsset> assets;
            for (const QString &id : ids) {
                chitra::LightAsset a;
                a.sourceId = source;
                a.assetId = id;
                a.filename = id + ".MOV";
                assets.push_back(a);
            }
            return db.upsertSource({source, source, source, "{}", 0, 0}) && fixtures::seedAssets(db, source, assets);
        };
        QVERIFY(seed("icloud", {"nothing", "medium-only", "thumb-cached"}));
        QVERIFY(seed("icloud_shared", {"shared"})); // a Shared Album's record may come without checksums
        const auto setMaster = [&dbPath](const QByteArray &set, const QByteArray &assetId) {
            sqlite3 *writer = nullptr;
            const QByteArray sql = "UPDATE masters SET " + set
                + " WHERE master_id=(SELECT master_id FROM assets WHERE asset_id='" + assetId + "');";
            const bool ok = sqlite3_open(QFile::encodeName(dbPath).constData(), &writer) == SQLITE_OK
                && sqlite3_exec(writer, sql.constData(), nullptr, nullptr, nullptr) == SQLITE_OK
                && sqlite3_changes(writer) == 1;
            sqlite3_close(writer);
            return ok;
        };
        QVERIFY(setMaster("medium_checksum='medium'", "medium-only"));
        const QString picture = dir.filePath("picture.png");
        QVERIFY(writeTestImage(picture, Qt::red, 640, 480));
        chitra::CacheManager cache(&db, root);
        QVERIFY(!cache.storeBytes("icloud|thumb-cached", chitra::CacheTier::Thumb, "jpg", readFile(picture)).isEmpty());

        chitra::PreviewPreparation prep(dbPath, root);
        QStringList asked;
        connect(&prep, &chitra::PreviewPreparation::thumbnailsNeeded, &prep,
                [&](const QString &source, const QStringList &ids) {
                    asked << ids;
                    for (const QString &id : ids) // as a download that failed
                        QMetaObject::invokeMethod(&prep, [&prep, source, id] {
                            prep.assetFailed(source, id, chitra::CacheTier::PreviewSource);
                        }, Qt::QueuedConnection);
                });
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(finished.size(), 1);
        asked.sort();
        QCOMPARE(asked, QStringList({"medium-only", "shared"}));
        QVERIFY(!cache.lookupPath("icloud|thumb-cached", chitra::CacheTier::Preview, false).isEmpty());

        // iCloud made a thumbnail since, and a sync brought it: that one is asked for.
        asked.clear();
        QVERIFY(setMaster("thumb_checksum='new'", "nothing"));
        prep.refresh();
        QTRY_COMPARE(finished.size(), 2);
        QVERIFY(asked.contains("nothing"));
    }

    // A pass over the library that had nothing to ask for isn't made again until something was written that
    // could need a preview, or one is removed. What failed or was cut short is, as ever.
    void previewPreparationLooksAgainOnlyAfterAWrite() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache"), dbPath = QDir(data).filePath("catalog.db");
        const auto paths = seedCapLibrary(data, root);
        for (auto it = paths.cbegin(); it != paths.cend(); ++it)
            if (it.key().startsWith("a20"))
                QVERIFY(writeTestImage(it.value(), Qt::blue, 400, 300));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, root);
        LibraryReads reads;
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy ready(&prep, &chitra::PreviewPreparation::previewReady);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        const auto scans = [&](const std::function<void()> &start) {
            const int before = reads.count(LibraryReads::Previews);
            const auto passes = finished.size();
            start();
            [&] { QTRY_COMPARE(finished.size(), passes + 1); }();
            return reads.count(LibraryReads::Previews) - before;
        };
        QVERIFY(scans([&] { prep.setEnabled(true); }) > 0);
        QCOMPARE(ready.size(), 20);
        QCOMPARE(scans([&] { prep.refresh(); }), 0);
        QVERIFY(execSql(dbPath, "INSERT OR REPLACE INTO sync_zones (source_id, zone_name, sync_token) VALUES ('icloud', 'PrimarySync', 'next');"));
        QCOMPARE(scans([&] { prep.refresh(); }), 0);

        // A preview removed is made again, from the thumbnail that is there.
        QVERIFY(db.removeCacheEntry("t-a2026-1", chitra::CacheTier::Preview, db.lookupCacheRelPath("t-a2026-1", chitra::CacheTier::Preview)));
        QVERIFY(scans([&] { prep.refresh(); }) > 0);
        QCOMPARE(ready.size(), 21);
        QVERIFY(db.hasCacheEntry("t-a2026-1", chitra::CacheTier::Preview));
        QCOMPARE(scans([&] { prep.refresh(); }), 0);

        // Another picture for a photo: asked for in every pass until it comes.
        QVERIFY(execSql(dbPath, "UPDATE masters SET thumb_checksum = 'edited' WHERE master_id = (SELECT master_id FROM assets WHERE asset_id = 'a2026-1');"));
        const auto fail = connect(&prep, &chitra::PreviewPreparation::thumbnailsNeeded, &prep, [&](const QString &source, const QStringList &ids) {
            for (const QString &id : ids)
                QMetaObject::invokeMethod(&prep, [&prep, source, id] { prep.assetFailed(source, id, chitra::CacheTier::PreviewSource); }, Qt::QueuedConnection);
        });
        for (int pass = 1; pass <= 3; ++pass) {
            QVERIFY(scans([&] { prep.refresh(); }) > 0);
            QCOMPARE(requests.size(), pass);
            QCOMPARE(requests.last()[1].toStringList(), QStringList("a2026-1"));
        }
        disconnect(fail);

        // Cut short by going offline with the request out: asked for again once back.
        prep.refresh();
        QTRY_COMPARE(requests.size(), 4);
        prep.offline();
        const auto passes = finished.size();
        prep.setEnabled(true); // the pass goes on to its end, and another one starts
        QTRY_COMPARE(requests.size(), 5);
        prep.assetReady("icloud", "a2026-1", chitra::CacheTier::PreviewSource,
                        cache.storeBytes("edited", chitra::CacheTier::PreviewSource, "jpg", readFile(paths.value("a2026-2"))));
        QTRY_COMPARE(finished.size(), passes + 2);
        QVERIFY(db.hasCacheEntry("edited", chitra::CacheTier::Preview));
        scans([&] { prep.refresh(); });
        QCOMPARE(scans([&] { prep.refresh(); }), 0);
        QCOMPARE(requests.size(), 5);
    }

    // A photo that iCloud listed no picture for is left alone without a request, but the grid may still get
    // its thumbnail. The next pass makes the preview of it, whether it came after or during one.
    void previewPreparationTakesAThumbnailICloudHadNotListed() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache"), dbPath = QDir(data).filePath("catalog.db");
        QVERIFY(QDir().mkpath(data));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        QVector<chitra::LightAsset> assets;
        for (const char *id : {"during", "after", "cached"}) { // read in this order
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = id;
            assets.push_back(a);
        }
        QVERIFY(db.upsertSource({"icloud", "icloud", "icloud", "{}", 0, 0}) && fixtures::seedAssets(db, "icloud", assets));
        const QString picture = dir.filePath("picture.png");
        QVERIFY(writeTestImage(picture, Qt::red, 640, 480));
        chitra::CacheManager cache(&db, root);
        const auto download = [&](const QString &key) {
            return !cache.storeBytes(key, chitra::CacheTier::Thumb, "jpg", readFile(picture)).isEmpty();
        };
        const auto prepared = [&](const QString &key) { return db.hasCacheEntry(key, chitra::CacheTier::Preview); };
        QVERIFY(download("icloud|cached"));

        LibraryReads reads;
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        connect(&prep, &chitra::PreviewPreparation::previewReady, &prep, [&](const QString &key) {
            if (key == "icloud|cached") // the pass has left "during" behind, and goes on
                QVERIFY(download("icloud|during"));
        });
        prep.setEnabled(true);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(prepared("icloud|cached"));
        QVERIFY(!prepared("icloud|during"));
        prep.refresh();
        QTRY_COMPARE(finished.size(), 2);
        QVERIFY(prepared("icloud|during"));

        const auto idle = [&] {
            const int before = reads.count(LibraryReads::Previews);
            const auto passes = finished.size();
            prep.refresh();
            [&] { QTRY_COMPARE(finished.size(), passes + 1); }();
            return reads.count(LibraryReads::Previews) == before;
        };
        QVERIFY(idle());
        QVERIFY(download("icloud|after"));
        QVERIFY(!idle());
        QVERIFY(prepared("icloud|after"));
        QVERIFY(idle());
        QCOMPARE(requests.size(), 0);
    }

    void previewPreparationReusesInterruptedCopiesAndFiltersSources() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache");
        const auto paths = seedCapLibrary(data, root);
        for (auto it = paths.cbegin(); it != paths.cend(); ++it)
            if (it.key().startsWith("a20"))
                QVERIFY(writeTestImage(it.value(), Qt::blue, 400, 300));
        const QString dbPath = QDir(data).filePath("catalog.db");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, root);
        {
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            chitra::LightAsset asset;
            asset.sourceId = "icloud_shared";
            asset.assetId = "shared-photo";
            asset.thumbChecksum = "t-" + asset.assetId;
            asset.filename = "fixture.jpg";
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {asset}));
            QVERIFY(!cache.storeBytes(asset.thumbChecksum, chitra::CacheTier::PreviewSource,
                                     "jpg", readFile(paths.value("a2026-1"))).isEmpty());
        }
        sqlite3 *writer = nullptr;
        QVERIFY(sqlite3_open(QFile::encodeName(dbPath).constData(), &writer) == SQLITE_OK);
        QCOMPARE(sqlite3_exec(writer, "UPDATE assets SET is_deleted=1 WHERE asset_id='a2023-5';", nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close(writer);
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy ready(&prep, &chitra::PreviewPreparation::previewReady);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(requests.size(), 0);
        QCOMPARE(ready.size(), 20); // nineteen active library photos plus the shared photo
        QVERIFY(!cache.lookupPath("t-shared-photo", chitra::CacheTier::Preview, false).isEmpty());
        QVERIFY(cache.lookupPath("t-shared-photo", chitra::CacheTier::PreviewSource, false).isEmpty());
        QVERIFY(cache.lookupPath("t-a2023-5", chitra::CacheTier::Preview, false).isEmpty());
    }

    void previewPreparationDoesNotPoisonAnOldSharedFingerprint() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db"), root = dir.filePath("cache");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::SourceInfo info;
        info.sourceId = "icloud";
        info.kind = "icloud";
        QVERIFY(db.upsertSource(info));
        chitra::LightAsset photo, other;
        photo.sourceId = other.sourceId = "icloud";
        photo.assetId = "photo";
        other.assetId = "other";
        photo.thumbChecksum = other.thumbChecksum = "old-fingerprint";
        QVERIFY(fixtures::seedAssets(db, "icloud", {photo, other}));
        chitra::CacheManager cache(&db, root);
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(requests.size(), 1);
        photo.thumbChecksum = "new-fingerprint"; // edit while the request is pending
        QVERIFY(fixtures::seedAssets(db, "icloud", {photo, other}));
        const QString red = dir.filePath("red.png");
        QVERIFY(writeTestImage(red, Qt::red, 640, 480));
        const QString source = cache.storeBytes("new-fingerprint", chitra::CacheTier::PreviewSource, "jpg", readFile(red));
        prep.assetReady("icloud", "photo", chitra::CacheTier::PreviewSource, source);
        prep.assetFailed("icloud", "other", chitra::CacheTier::PreviewSource);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(cache.lookupPath("old-fingerprint", chitra::CacheTier::Preview, false).isEmpty());
        prep.refresh();
        QTRY_COMPARE(requests.size(), 2);
        QVERIFY(!requests[1][1].toStringList().contains("photo")); // reuse the correctly keyed working copy
        prep.assetFailed("icloud", "other", chitra::CacheTier::PreviewSource);
        QTRY_COMPARE(finished.size(), 2);
        const QImage preview(cache.lookupPath("new-fingerprint", chitra::CacheTier::Preview, false));
        QVERIFY(!preview.isNull());
        QVERIFY(preview.pixelColor(80, 60).red() > 240);
    }

    void previewPreparationStopsAtWriteFailureInsteadOfFillingTheDisk() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache");
        seedCapLibrary(data, root);
        chitra::PreviewPreparation prep(QDir(data).filePath("catalog.db"), root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy errors(&prep, &chitra::PreviewPreparation::error);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(requests.size(), 1);
        const QStringList first = requests[0][1].toStringList();
        QCOMPARE(first.size(), 16);
        const QString image = dir.filePath("download.png");
        QVERIFY(writeTestImage(image, Qt::red, 640, 480));
        QVERIFY(write(QDir(root).filePath("previews"), "blocks writes"));
        chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, root);
        prep.assetReady("icloud", first[0], chitra::CacheTier::PreviewSource,
            cache.storeBytes("t-" + first[0], chitra::CacheTier::PreviewSource, "jpg", readFile(image)));
        QTRY_COMPARE(errors.size(), 1);
        for (int i = 1; i < first.size(); ++i)
            prep.assetFailed("icloud", first[i], chitra::CacheTier::PreviewSource);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(requests.size(), 1); // no request for the remaining library
    }

    void previewPreparationKeepsWorkingCopyAfterWriteFailureAndRecovers() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db"), root = dir.filePath("cache");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::SourceInfo info;
        info.sourceId = "icloud";
        info.kind = "icloud";
        QVERIFY(db.upsertSource(info));
        chitra::LightAsset asset;
        asset.sourceId = "icloud";
        asset.assetId = "photo";
        asset.thumbChecksum = "thumb-photo";
        QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
        chitra::CacheManager cache(&db, root);
        const QString image = dir.filePath("image.png");
        QVERIFY(writeTestImage(image, Qt::red, 400, 300));
        const QString source = cache.storeBytes("thumb-photo", chitra::CacheTier::PreviewSource, "jpg", readFile(image));
        QVERIFY(!source.isEmpty());
        // Start with no cached source, then deliver it as an actual download.
        const QByteArray bytes = readFile(source);
        QVERIFY(cache.discardPreviewSource("thumb-photo"));
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy errors(&prep, &chitra::PreviewPreparation::error);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(requests.size(), 1);
        QCOMPARE(cache.storeBytes("thumb-photo", chitra::CacheTier::PreviewSource, "jpg", bytes), source);
        QVERIFY(write(QDir(root).filePath("previews"), "blocks directory creation"));
        prep.assetReady("icloud", "photo", chitra::CacheTier::PreviewSource, source);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(errors.size(), 1);
        QVERIFY(QFileInfo::exists(source));
        QVERIFY(cache.lookupPath("thumb-photo", chitra::CacheTier::Preview, false).isEmpty());
        QVERIFY(QFile::remove(QDir(root).filePath("previews")));
        prep.refresh();
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(requests.size(), 1); // recovery used the retained working pixels
        QVERIFY(!QFileInfo::exists(source));
        QVERIFY(!cache.lookupPath("thumb-photo", chitra::CacheTier::Preview, false).isEmpty());
    }

    // Background preview preparation opens the catalog without migrating it (#735).
    void previewPreparationLeavesOldCatalogUntouched() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QString root = dir.filePath("cache");
        QVector<chitra::MigrationStep> steps = chitra::SchemaMigrations::load(chitra::SchemaMigrations::defaultDirectory());
        QVERIFY(steps.size() >= 2);
        steps.removeLast();
        const int oldVersion = steps.last().version;
        sqlite3 *raw = nullptr;
        QCOMPARE(sqlite3_open(dbPath.toUtf8().constData(), &raw), SQLITE_OK);
        QCOMPARE(chitra::SchemaMigrations::migrate(raw, dbPath, steps).status, chitra::MigrationOutcome::Status::Migrated);
        QCOMPARE(sqlite3_close(raw), SQLITE_OK);

        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(finished.size(), 1);

        QCOMPARE(sqlite3_open_v2(dbPath.toUtf8().constData(), &raw, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
        QCOMPARE(chitra::SchemaMigrations::userVersion(raw), oldVersion);
        QCOMPARE(sqlite3_close(raw), SQLITE_OK);
        QVERIFY(!QDir(chitra::SchemaMigrations::backupDirectory(dbPath)).exists());
    }

    void cacheLimitSettingIsAutoByDefault() {
        using chitra::cachelimit::fixedBytes;
        for (const QVariant &off : {QVariant(), QVariant(0.0), QVariant(-1.0), QVariant("abc"), QVariant("")})
            QVERIFY2(!fixedBytes(off).has_value(), qPrintable(off.toString()));
        QCOMPARE(fixedBytes(2.5).value_or(0), qint64(2.5 * 1024 * 1024 * 1024));
        QCOMPARE(fixedBytes(5000.0).value_or(0), qint64(chitra::cachelimit::kMaxFixedGb) * chitra::cachelimit::kGiB);
    }


    // The limit: Auto is 10% of the disk, a fixed limit replaces that ceiling, and
    // either is lowered (never below 2 GB) when other files leave less than 10% of
    // the disk free. Thumbnails get up to 75%, Tier 2 the rest.
    void cacheLimitAccountsForRetainedPreviews() {
        using namespace chitra::cachelimit;
        const qint64 G = kGiB;
        const auto limit = compute(10 * G, 500 * G, 400 * G, 6 * G, 2 * G, G);
        QCOMPARE(limit.limitBytes, 10 * G);
        QCOMPARE(limit.thumbCapBytes, qint64(6.5 * G));
        QCOMPARE(limit.tier2BudgetBytes, 3 * G);
        const auto lowDisk = compute(std::nullopt, 500 * G, 38 * G, 15 * G, 5 * G, 2 * G);
        QCOMPARE(lowDisk.limitBytes, 10 * G); // every cached byte counts as occupied room
        QVERIFY(lowDisk.lowDisk);
        const auto full = compute(10 * G, 500 * G, 400 * G, 6 * G, 2 * G, 12 * G);
        QCOMPARE(full.thumbCapBytes, 0);
        QCOMPARE(full.tier2BudgetBytes, 0);
    }

    void cacheLimitFollowsTheDiskAndItsFreeSpace() {
        using namespace chitra::cachelimit;
        const qint64 G = kGiB;
        const auto close = [](qint64 a, qint64 b) { return qAbs(a - b) <= 1; };

        // A roomy 500 GB disk: Auto is 50 GB, whatever the cache holds.
        auto l = compute(std::nullopt, 500 * G, 400 * G, 6 * G, 3 * G);
        QVERIFY(close(l.limitBytes, 50 * G));
        QVERIFY(!l.lowDisk);
        QVERIFY(close(l.thumbCapBytes, qint64(37.5 * G)));
        QVERIFY(close(l.tier2BudgetBytes, 44 * G)); // the room thumbnails don't use
        // Growing the cache takes the same bytes from free space: the limit stays put.
        QCOMPARE(compute(std::nullopt, 500 * G, 380 * G, 26 * G, 3 * G).limitBytes, l.limitBytes);

        // A small 32 GB disk: 10% of it.
        QVERIFY(close(compute(std::nullopt, 32 * G, 20 * G, 0, 0).limitBytes, qint64(3.2 * G)));
        // A tiny one: never below the 2 GB floor.
        QCOMPARE(compute(std::nullopt, 8 * G, 6 * G, 0, 0).limitBytes, kFloorBytes);
        // Before it was measured, never more than it turns out to be.
        QCOMPARE(least(std::nullopt).limitBytes, kFloorBytes);
        QCOMPARE(least(50 * G).limitBytes, kFloorBytes);
        QCOMPARE(least(G / 2).limitBytes, G / 2);

        // Other files fill the 500 GB disk: 20 GB cached + 40 GB free - 50 GB reserve.
        l = compute(std::nullopt, 500 * G, 40 * G, 15 * G, 5 * G);
        QVERIFY(l.lowDisk);
        QVERIFY(close(l.limitBytes, 10 * G));
        // Thumbnails over their share leave Tier 2 a quarter of the limit.
        QVERIFY(close(l.tier2BudgetBytes, qint64(2.5 * G)));
        // Completely full: the floor.
        l = compute(std::nullopt, 500 * G, 0, 1 * G, 0);
        QVERIFY(l.lowDisk);
        QCOMPARE(l.limitBytes, kFloorBytes);

        // A fixed limit replaces the ceiling, and the low-disk guard still applies.
        l = compute(8 * G, 500 * G, 400 * G, 0, 0);
        QCOMPARE(l.limitBytes, 8 * G);
        QVERIFY(!l.lowDisk);
        l = compute(100 * G, 500 * G, 40 * G, 15 * G, 5 * G);
        QVERIFY(l.lowDisk);
        QVERIFY(close(l.limitBytes, 10 * G));
        // A fixed limit below the floor is kept as set.
        QCOMPARE(compute(G, 500 * G, 0, 0, 0).limitBytes, G);

        // Free space unknown (or CHITRA_CACHE_DISK_GUARD=0): Auto still follows the disk
        // size, and nothing lowers either limit.
        l = compute(std::nullopt, 500 * G, -1, 15 * G, 5 * G);
        QVERIFY(close(l.limitBytes, 50 * G));
        QVERIFY(!l.lowDisk);
        QCOMPARE(compute(100 * G, 500 * G, -1, 15 * G, 5 * G).limitBytes, 100 * G);

        // Disk size unknown: Auto falls back to 10 GB; a fixed limit is used as is.
        QCOMPARE(compute(std::nullopt, 0, -1, 0, 0).limitBytes, kUnknownDiskBytes);
        QCOMPARE(compute(30 * G, 0, -1, 0, 0).limitBytes, 30 * G);
    }

    // Auto on a test disk keeps every file of this tiny cache; a fixed limit is applied
    // off the GUI thread at startup: the oldest thumbnails go first (the newest year
    // stays), Tier 2 gets what thumbnails leave, and Diagnostics reports what it kept.
    void backendAppliesTheCacheLimit() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const auto paths = seedCapLibrary(opts.dataDir, opts.cacheDir);
        QCOMPARE(paths.size(), 24);
        {
            chitra::Backend backend(opts, new FakeFilePicker);
            QCOMPARE(backend.cacheLimitGb(), 0);
            QTRY_COMPARE(backend.thumbnailFiles(), 22);
            QVERIFY(backend.cacheLimitInForceGb() >= 2.0);
            QCOMPARE(backend.cacheThumbMb(), 22000.0 / (1024 * 1024));
            QCOMPARE(backend.cacheOriginalsMb(), 10000.0 / (1024 * 1024));
            QCOMPARE(backend.thumbnailProjectedMb(), 22000.0 / (1024 * 1024)); // 20 photos, 22 files
            QVERIFY(!backend.thumbnailsKeptSince().isValid());
        }
        for (const QString &path : paths)
            QVERIFY2(QFileInfo::exists(path), qPrintable(path));

        // 16,000 bytes: thumbnails may keep 12,000, Tier 2 gets the other 4,000.
        QVERIFY(writeConfig(opts, "[cache]\nlimit_gb = " + QByteArray::number(16000.0 / (1024.0 * 1024 * 1024), 'g', 17) + "\n"));
        chitra::Backend backend(opts, new FakeFilePicker);
        QCOMPARE(backend.cacheLimitGb(), 1); // shown as the smallest whole GB
        QTRY_VERIFY(!QFileInfo::exists(paths.value("a2023-5")));
        QTRY_COMPARE(backend.thumbnailFiles(), 11);
        QCOMPARE(backend.thumbnailsKeptSince(), QDate(2025, 3, 1));
        QVERIFY(QFileInfo::exists(paths.value("a2026-1")));
        QTRY_VERIFY(!QFileInfo::exists(paths.value("display")));
        QVERIFY(!QFileInfo::exists(paths.value("original")));
        QTRY_COMPARE(backend.cacheOriginalsMb(), 0.0);
        QCOMPARE(backend.totalCount(), 20);
    }

    // Regression: PreviewPreparation must not start writing previews when auth_state=authenticated
    // arrives before startup's initial cache-limit pass has measured previewBytes against limitBytes.
    void previewPreparationWaitsForCacheLimitMeasurement() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            chitra::SourceInfo icloud;
            icloud.sourceId = "icloud";
            icloud.kind = "icloud";
            icloud.label = "iCloud Photos";
            QVERIFY(db.upsertSource(icloud));
            chitra::CacheManager cache(&db, opts.cacheDir);
            QVector<chitra::LightAsset> assets;
            const QByteArray jpg = tinyJpeg();
            for (const auto &[prefix, day] : {std::pair{QString("new"), QDate(2026, 11, 15)},
                                              std::pair{QString("old"), QDate(2015, 6, 15)}}) {
                for (int i = 0; i < 2; ++i) {
                    chitra::LightAsset a;
                    a.sourceId = "icloud";
                    a.assetId = QString("%1-%2").arg(prefix).arg(i);
                    a.filename = a.assetId + ".jpg";
                    a.thumbChecksum = "t-" + a.assetId;
                    a.localDay = day.year() * 10000 + day.month() * 100 + day.day();
                    a.captureEpochMs = QDateTime(day, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
                    a.width = 96;
                    a.height = 72;
                    assets.push_back(a);
                    QVERIFY(!cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "jpg", jpg).isEmpty());
                }
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
        }
        // Evict the 2 old thumbnails (preserving 2 previews) while keeping the 2 newest-year thumbnails.
        const auto capped = chitra::ThumbnailCap::enforce(dbPath, opts.cacheDir, 1);
        QCOMPARE(capped.evicted, 2);
        QCOMPARE(chitra::ThumbnailCap::measure(dbPath).previewFiles, 2);

        // Tiny limit (~10 bytes): previewBytes already exceeds limitBytes.
        QVERIFY(writeConfig(opts, "[cache]\nlimit_gb = 0.00000001\nprepare_previews = true\n"));
        const QString mock = dir.filePath("auth-only");
        QVERIFY(write(mock,
                      "#!/usr/bin/env python3\nimport json, sys\n"
                      "for line in sys.stdin:\n"
                      "    msg = json.loads(line)\n"
                      "    if msg.get('cmd') == 'auth_resume':\n"
                      "        print(json.dumps({'event': 'auth_state', 'state': 'authenticated'}), flush=True)\n"
                      "    elif msg.get('cmd') == 'shutdown': break\n"));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.syncExecutable = standIn(mock);
        opts.autoStartICloud = true;

        // Hold m_ioPool busy so auth_state=authenticated arrives before startup's runCacheLimitEnforce().
        auto gate = std::make_shared<QSemaphore>(0);
        int heldWorkers = 0;
        opts.onIoPool = [gate, &heldWorkers](QThreadPool *pool) {
            heldWorkers = pool->maxThreadCount();
            for (int i = 0; i < heldWorkers; ++i)
                pool->start([gate] { gate->acquire(); });
        };

        chitra::Backend backend(opts, new FakeFilePicker);
        const auto releaseGate = qScopeGuard([gate, &heldWorkers] {
            if (heldWorkers > 0)
                gate->release(heldWorkers);
        });
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        // auth_state=authenticated runs setEnabled() synchronously on the GUI thread; until the
        // startup cache-limit pass finishes, PreviewPreparation must remain disabled (even if a
        // cache-stat refresh is requested while enforcement is pending).
        QVERIFY(!backend.previewPreparationEnabled());
        backend.refreshCacheStats();
        QVERIFY(!backend.previewPreparationEnabled());
        gate->release(std::exchange(heldWorkers, 0));
        QTRY_COMPARE(backend.thumbnailFiles(), 4);
        QVERIFY(!backend.previewPreparationEnabled());
        QCOMPARE(chitra::ThumbnailCap::measure(dbPath).previewFiles, 2);
    }

    // Turning Auto off fixes the limit at the one in force; the setter saves it and Auto
    // removes it again.
    void cacheLimitRunsDuringContinuousAssetArrivals() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const auto paths = seedCapLibrary(opts.dataDir, opts.cacheDir);
        QVERIFY(!paths.isEmpty());
        const QString mock = dir.filePath("continuous-arrivals");
        const QString rel = QDir(opts.cacheDir).relativeFilePath(paths.value("a2026-1"));
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\nimport json, sys, threading\n"
            "stop=threading.Event()\n"
            "def send():\n"
            "    while not stop.wait(0.1):\n"
            "        print(json.dumps({'event':'asset_ready','source_id':'icloud','asset_id':'a2026-1',"
            "'tier':'thumb','cache_key':'t-a2026-1','rel_path':") + QJsonDocument(QJsonArray{rel}).toJson(QJsonDocument::Compact).trimmed().mid(1).chopped(1) + QByteArray(
            "}),flush=True)\n"
            "for line in sys.stdin:\n"
            "    msg=json.loads(line)\n"
            "    if msg.get('cmd')=='auth_resume': threading.Thread(target=send,daemon=True).start()\n"
            "    elif msg.get('cmd')=='shutdown': stop.set(); break\n");
        QVERIFY(write(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.syncExecutable = standIn(mock);
        opts.autoStartICloud = true;
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.cacheThumbMb(), 22000.0 / (1024 * 1024));
        chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, opts.cacheDir);
        QVERIFY(!cache.storeBytes("additional", chitra::CacheTier::Thumb, "jpg", QByteArray(1024 * 1024, 'x')).isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(backend.cacheThumbMb(), (22000.0 + 1024 * 1024) / (1024 * 1024), 15000);
    }

    // A config.toml that can't be read at startup hides the user's cache limit; Auto could
    // be far below it, so until the file can be read only the low-disk guard evicts (the
    // largest limit there can be), and the disk still can't fill up.
    void cacheLimitWaitsForAnUnreadableConfig() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QHash<QString, QString> seeded = seedCapLibrary(opts.dataDir, opts.cacheDir);
        writeConfig(opts, "[cache]\nlimit_gb = 1\n");
        QVERIFY(QFile::setPermissions(opts.configPath, QFileDevice::WriteOwner));
        chitra::Backend backend(opts, new FakeFilePicker);
        // The pass runs, under the largest limit or the disk's own guard (at least the 2 GB floor).
        QTRY_VERIFY(backend.cacheLimitInForceGb() >= 2.0);
        QCOMPARE(backend.cacheLimitGb(), 0);
        for (const QString &path : seeded)
            QVERIFY2(QFileInfo::exists(path), qPrintable(path));
        QVERIFY(QFile::setPermissions(opts.configPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        QTRY_COMPARE(backend.cacheLimitInForceGb(), 1.0);
        QCOMPARE(backend.cacheLimitGb(), 1);
    }

    void backendCacheLimitSetterPersists() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        seedCapLibrary(opts.dataDir, opts.cacheDir);
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_VERIFY(backend.cacheLimitInForceGb() > 0);
        QSignalSpy changed(&backend, &chitra::Backend::cacheChanged);
        backend.setCacheLimitGb(1);
        QCOMPARE(backend.cacheLimitGb(), 1);
        QVERIFY(changed.count() >= 1);
        // Below the 2 GB floor, so the low-disk guard can't lower it on any test machine.
        QTRY_COMPARE(backend.cacheLimitInForceGb(), 1.0);
        // Saved to config.toml off the GUI thread; Auto is the default, so it leaves the file.
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("[cache]\nlimit_gb = 1\n"));
        backend.setCacheLimitGb(0);
        QCOMPARE(backend.cacheLimitGb(), 0);
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("[cache]\n"));
    }

    // #64: Qt's image reader thread owns and deletes image responses while decode
    // threads finish and post their results. A response must never be posted to after
    // it was deleted (a QPointer read on the decode thread raced with that and crashed
    // about once per hundred cold starts on CI). The thumbnails here are junk bytes, so
    // every request goes to the decode pool and posts a placeholder back quickly.
    // Under the sanitizer profile a post to a deleted response fails the run.
    void imageResponsesCanBeDeletedWhileDecodesFinish() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QCOMPARE(seedCapLibrary(opts.dataDir, opts.cacheDir).size(), 24);
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), 20);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        std::atomic<int> delivered{0};
        const auto reader = [&](int seed) {
            // One request in flight per reader, deleted 0-20 ms later: across the run
            // some deletions land while a decode thread is posting its result.
            for (int i = 0; i < 250; ++i) {
                const int n = (i * 7 + seed) % 20;
                const QString id = QStringLiteral("thumb/icloud%7Ca%1-%2").arg(2023 + n / 5).arg(n % 5 + 1);
                QQuickImageResponse *resp = provider->requestImageResponse(id, QSize(64, 64));
                QThread::usleep((i * 997 + seed * 211) % 20000);
                if (i % 50 == 0) {
                    // Keep one now and then: results still arrive on the reader thread.
                    QSignalSpy done(resp, &QQuickImageResponse::finished);
                    QDeadlineTimer deadline(5000);
                    while (done.isEmpty() && !deadline.hasExpired())
                        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
                    if (!done.isEmpty() && resp->errorString().isEmpty())
                        delivered.fetch_add(1);
                }
                delete resp;
                QCoreApplication::processEvents();
            }
        };
        std::vector<std::unique_ptr<QThread>> readers;
        for (int t = 0; t < 4; ++t) {
            readers.emplace_back(QThread::create(reader, t));
            readers.back()->start();
        }
        for (auto &t : readers)
            QVERIFY(t->wait(120000));
        QCOMPARE(delivered.load(), 4 * 5);
    }

    // #522: images are looked up through kept statements on a connection of their own. Several
    // threads use it at once (Qt's reader, the decoders), here with chitra-sync's and the
    // app's own writes going on and responses deleted while results are posted. Every image that
    // arrives is the one asked for, and an image never waits for the app's shared connection.
    void imageLookupsRunBesideCatalogWrites() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        constexpr int kPhotos = 24;
        const auto colorOf = [](int n) { return qRgb(10 * n, 255 - 10 * n, n % 2 ? 200 : 40); };
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::CacheManager cache(&db, opts.cacheDir);
            QVector<chitra::LightAsset> assets;
            for (int n = 0; n < kPhotos; ++n) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QStringLiteral("p%1").arg(n);
                a.filename = a.assetId + ".PNG";
                a.thumbChecksum = QStringLiteral("t%1").arg(n);
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL + n;
                assets.push_back(a);
                QImage img(16, 16, QImage::Format_RGB32);
                img.fill(colorOf(n));
                QByteArray png;
                QBuffer buffer(&png);
                QVERIFY(buffer.open(QIODevice::WriteOnly) && img.save(&buffer, "PNG"));
                QVERIFY(!cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png).isEmpty());
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
        }
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), kPhotos);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        std::atomic<bool> stop{false};
        std::atomic<int> writes{0}, wrong{0}, delivered{0};
        const auto writer = [&](chitra::CatalogDb *db) {
            for (int i = 0; !stop.load(); ++i) {
                if (db->recordCacheEntry(QStringLiteral("w%1").arg(i % 50), chitra::CacheTier::Preview, "previews/w.jpg", i, i))
                    ++writes;
                QThread::usleep(200);
            }
        };
        chitra::CatalogDb sync(dbPath);
        QVERIFY(sync.open());
        std::vector<std::unique_ptr<QThread>> writers, readers;
        for (chitra::CatalogDb *db : {&sync, backend.database()})
            writers.emplace_back(QThread::create(writer, db));
        for (int seed = 0; seed < 4; ++seed) {
            readers.emplace_back(QThread::create([&, seed] {
                for (int i = 0; i < 100; ++i) {
                    const auto request = [&](int n, int size) {
                        return std::unique_ptr<QQuickImageResponse>(provider->requestImageResponse(
                            QStringLiteral("thumb/icloud%7Cp%1").arg(n), QSize(size, 100 + seed)));
                    };
                    // A size of its own each time, so none comes from memory. These are deleted 0 to
                    // 150 us later, about when a decoder is done and posts its result.
                    for (int k = 0; k < 40; ++k) {
                        const auto gone = request(k % kPhotos, 1000 + 40 * i + k);
                        QElapsedTimer t;
                        t.start();
                        while (t.nsecsElapsed() < (i * 40 + k) * 7919 % 150000) { }
                    }
                    const int n = (i * 7 + seed * 5) % kPhotos;
                    const auto resp = request(n, 100 + i);
                    QSignalSpy done(resp.get(), &QQuickImageResponse::finished);
                    const QDeadlineTimer deadline(10000);
                    while (done.isEmpty() && !deadline.hasExpired())
                        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
                    const std::unique_ptr<QQuickTextureFactory> pixels(done.isEmpty() ? nullptr : resp->textureFactory());
                    ++delivered;
                    if (!pixels || pixels->image().pixel(8, 8) != colorOf(n))
                        ++wrong;
                }
            }));
        }
        for (auto &t : writers)
            t->start();
        for (auto &t : readers)
            t->start();
        for (auto &t : readers)
            QVERIFY(t->wait(120000));
        stop = true;
        for (auto &t : writers)
            QVERIFY(t->wait(20000));
        QCOMPARE(delivered.load(), 400);
        QCOMPARE(wrong.load(), 0);
        QVERIFY(writes.load() > 0);

        // The app's connection is held by a write that waits for chitra-sync's lock.
        QCOMPARE(sqlite3_exec(sync.handle(), "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr), SQLITE_OK);
        QSemaphore writing;
        sqlite3 *shared = backend.database()->handle();
        sqlite3_trace_v2(shared, SQLITE_TRACE_STMT, [](unsigned, void *ctx, void *stmt, void *) {
            if (strstr(sqlite3_sql(static_cast<sqlite3_stmt *>(stmt)), "INSERT INTO sources"))
                static_cast<QSemaphore *>(ctx)->release();
            return 0;
        }, &writing);
        std::atomic<bool> written{false};
        std::unique_ptr<QThread> blocked(QThread::create([&] {
            written = backend.database()->upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
        }));
        blocked->start();
        QVERIFY(writing.tryAcquire(1, 10000));
        std::unique_ptr<QQuickImageResponse> resp(provider->requestImageResponse("thumb/icloud%7Cp3", QSize(90, 90)));
        QCOMPARE(sqlite3_exec(sync.handle(), "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
        QVERIFY(blocked->wait(10000));
        sqlite3_trace_v2(shared, 0, nullptr, nullptr);
        QVERIFY(written.load()); // had the image waited for it, it would have given up by the COMMIT
    }

    // A tile's URL names the thumbnail by its whole checksum, so one on disk is drawn after one
    // catalog read. One that isn't there is still asked for, under the photo it belongs to.
    void tileUrlsFindTheCachedThumbnailByItself() {
        QTemporaryDir dir;
        const QString checksum = "AbCdEf+/0123456789==and-more";
        QVERIFY(writeTestImage(dir.filePath("t.png"), QColor("#20a050")));
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
        QVector<chitra::LightAsset> assets(2);
        for (int i = 0; i < 2; ++i) {
            assets[i].sourceId = "icloud";
            assets[i].assetId = QStringLiteral("p%1").arg(i);
            assets[i].filename = "p.jpg";
            assets[i].thumbChecksum = checksum + QString::number(i);
            assets[i].localDay = 20260301;
            assets[i].captureEpochMs = 1772366400000LL - i;
        }
        QVERIFY(fixtures::seedAssets(db, "icloud", assets));
        chitra::CacheManager cache(&db, dir.filePath("cache"));
        QVERIFY(!cache.storeBytes(checksum + "0", chitra::CacheTier::Thumb, "png", readFile(dir.filePath("t.png"))).isEmpty());
        chitra::PhotoRowModel model;
        model.setAssets(assets);
        const auto id = [&](int i) {
            return QUrl(model.assetAt(i).value("thumbUrl").toString()).toString(QUrl::RemoveScheme | QUrl::RemoveAuthority).mid(1);
        };

        QStringList fetched;
        chitra::ThumbImageProvider provider(&db, &cache, [&](const QString &source, const QString &asset, chitra::CacheTier, bool) {
            fetched << source + "|" + asset;
        }, {});
        static std::atomic<int> assetReads;
        assetReads = 0;
        const auto trace = [](sqlite3 *conn, const char **, const void *) {
            sqlite3_trace_v2(conn, SQLITE_TRACE_STMT, [](unsigned, void *, void *stmt, void *) {
                assetReads += strstr(sqlite3_sql(static_cast<sqlite3_stmt *>(stmt)), "FROM assets") != nullptr;
                return 0;
            }, nullptr);
            return SQLITE_OK;
        };
        // Also counts on the provider's own connection, which its first request opens.
        const auto hook = reinterpret_cast<void (*)()>(+trace);
        QCOMPARE(sqlite3_auto_extension(hook), SQLITE_OK);
        const auto unhook = qScopeGuard([&] { sqlite3_cancel_auto_extension(hook); });
        const auto cached = requestImage(&provider, id(0), QSize(32, 24));
        QCOMPARE(assetReads.load(), 0);
        QVERIFY(cached->errorString().isEmpty());
        const std::unique_ptr<QQuickTextureFactory> pixels(cached->textureFactory());
        QCOMPARE(pixels->image().pixelColor(5, 5), QColor("#20a050"));
        QCOMPARE(fetched, QStringList());
        const std::unique_ptr<QQuickImageResponse> missing(provider.requestImageResponse(id(1), QSize(32, 24)));
        QCOMPARE(fetched, QStringList{"icloud|p1"});
        QCOMPARE(assetReads.load(), 1);
    }

    // Images that wait for a download fail together when nothing can bring it: the viewer's when it can't be asked
    // for, all of them when the source goes. Only what the viewer shows whole is named, for it to say so.
    void waitingImagesFailByTierOrAllTogether() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        for (const char *source : {"icloud", "icloud_shared"}) {
            QVERIFY(db.upsertSource({source, source, source, "{}", 0, 0}));
            QVector<chitra::LightAsset> assets(3);
            for (int i = 0; i < 3; ++i) {
                assets[i].sourceId = source;
                assets[i].assetId = QStringLiteral("p%1").arg(i);
                assets[i].filename = "p.jpg";
                assets[i].thumbChecksum = QStringLiteral("%1-%2").arg(source).arg(i);
                assets[i].localDay = 20260301;
                assets[i].captureEpochMs = 1772366400000LL - i;
            }
            QVERIFY(fixtures::seedAssets(db, source, assets));
        }
        chitra::CacheManager cache(&db, dir.filePath("cache"));
        chitra::ThumbImageProvider provider(&db, &cache, {}, {});
        const QSize size(64, 64);
        // Of each source a thumbnail, a photo in the viewer and a zoomed part of another.
        std::vector<std::unique_ptr<QQuickImageResponse>> thumbs, viewers;
        const auto ask = [&] {
            thumbs.clear();
            viewers.clear();
            for (const QString source : {"icloud", "icloud_shared"}) {
                thumbs.emplace_back(provider.requestImageResponse("thumb/" + source + "%7Cp0", size));
                viewers.emplace_back(provider.requestImageResponse("display/" + source + "%7Cp1?r=0", size));
                viewers.emplace_back(provider.requestImageResponse("region/" + source + "%7Cp2?x=0&y=0&w=0.5&h=0.5", size));
            }
        };
        const auto errors = [](const std::vector<std::unique_ptr<QQuickImageResponse>> &responses) {
            QStringList out;
            for (const auto &response : responses)
                out << response->errorString();
            return out;
        };
        const auto sorted = [](QStringList list) {
            list.sort();
            return list;
        };
        const QStringList shown{"icloud_shared|p1", "icloud|p1"};
        ask();
        QCOMPARE(sorted(provider.failWaitersFor("no way", chitra::CacheTier::Display)), shown);
        QTRY_COMPARE(errors(viewers), QStringList(4, "no way"));
        QCOMPARE(errors(thumbs), QStringList(2, ""));
        for (const char *source : {"icloud", "icloud_shared"}) {
            QVERIFY(provider.hasLiveWaiter(source, "p0", chitra::CacheTier::Thumb));
            QVERIFY(!provider.hasLiveWaiter(source, "p1", chitra::CacheTier::Display));
            QVERIFY(!provider.hasLiveWaiter(source, "p2", chitra::CacheTier::Display));
        }
        QCOMPARE(provider.failWaitersFor("gone"), QStringList());
        QTRY_COMPARE(errors(thumbs), QStringList(2, "gone"));

        ask();
        QCOMPARE(sorted(provider.failWaitersFor("gone")), shown);
        QTRY_COMPARE(errors(viewers), QStringList(4, "gone"));
        QTRY_COMPARE(errors(thumbs), QStringList(2, "gone"));
    }

    // The cache folder may be a link (a cache on another disk). Files are found through it, and
    // rows that point outside it, by path or by link, are not.
    void cacheRootMayBeALink() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("disk/cache")));
        QVERIFY(QFile::link(dir.filePath("disk/cache"), dir.filePath("cache")));
        QVERIFY(write(dir.filePath("disk/outside.jpg"), "x"));
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        const chitra::CacheManager cache(&db, dir.filePath("cache"));
        QVERIFY(!chitra::CacheManager(&db, dir.filePath("cache")).storeBytes("in", chitra::CacheTier::Thumb, "jpg", "x").isEmpty());
        QVERIFY(QFile::link(dir.filePath("disk/outside.jpg"), dir.filePath("cache/link.jpg")));
        QVERIFY(db.recordCacheEntry("out", chitra::CacheTier::Thumb, "../outside.jpg", 1, 1));
        QVERIFY(db.recordCacheEntry("link", chitra::CacheTier::Thumb, "link.jpg", 1, 1));
        const QString found = cache.lookupPath("in", chitra::CacheTier::Thumb);
        QVERIFY2(found.startsWith(QDir(dir.filePath("disk/cache")).canonicalPath() + "/thumbs/"), qPrintable(found));
        QCOMPARE(readFile(found), QByteArray("x"));
        QCOMPARE(cache.lookupPath("out", chitra::CacheTier::Thumb), QString());
        QCOMPARE(cache.lookupPath("link", chitra::CacheTier::Thumb), QString());
        QCOMPARE(chitra::CacheManager::findPath(db, dir.filePath("cache"), "in", chitra::CacheTier::Thumb), found);
    }

    // #115: the same race for map tiles. Many responses wait for one tile. Once the first
    // is delivered, the reader thread deletes the others from the far end while the render
    // thread is still posting its way towards them, so the two meet in every round.
    void mapTileResponsesCanBeDeletedWhileTilesFinish() {
        constexpr int kRounds = 200;
        std::atomic<int> delivered{0};
        std::unique_ptr<QThread> reader(QThread::create([&] {
            chitra::MapTileProvider provider;
            for (int i = 0; i < kRounds; ++i) {
                // A new tile each round, as a cached one is posted from this thread. Large
                // ones over land render slowly enough for every request to be waiting.
                const QString id = QStringLiteral("dark/6/%1/%2").arg(32 + i % 16).arg(16 + i / 16);
                std::vector<std::unique_ptr<QQuickImageResponse>> responses;
                for (int n = 0; n < 1000; ++n)
                    responses.emplace_back(provider.requestImageResponse(id, QSize(1024, 1024)));
                bool done = false;
                QObject::connect(responses.front().get(), &QQuickImageResponse::finished, [&] {
                    while (responses.size() > 1) {
                        if (responses.size() % 2) // cancelled first, as Qt does, or just deleted
                            responses.back()->cancel();
                        responses.pop_back();
                    }
                    done = true;
                });
                QDeadlineTimer deadline(5000);
                while (!done && !deadline.hasExpired())
                    QCoreApplication::processEvents();
                std::unique_ptr<QQuickTextureFactory> tile(responses.front()->textureFactory());
                if (done && tile && tile->textureSize() == QSize(1024, 1024))
                    delivered.fetch_add(1);
            }
        }));
        reader->start();
        QVERIFY(reader->wait(120000));
        QCOMPARE(delivered.load(), kRounds);
    }

    // F0.8c: decoded thumbnails are bounded by a byte budget the grid sizes from its
    // viewport, viewer images live apart and go when the viewer closes, and a hidden
    // window drops them all.
    void decodedImageMemoryFollowsTheViewport() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo source;
            source.sourceId = "icloud";
            source.kind = "icloud";
            source.label = "iCloud Photos";
            source.configJson = "{}";
            QVERIFY(db.upsertSource(source));
            const QString png = dir.filePath("photo.png");
            QVERIFY(writeTestImage(png, QColor("#2050d0"), 400, 300));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 40; ++i) {
                chitra::LightAsset a;
                a.sourceId = source.sourceId;
                a.assetId = QString("p%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL - i * 1000;
                a.width = 400;
                a.height = 300;
                files.insert(a.assetId, png);
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, source.sourceId, assets, files));
        }
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), 40);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        using P = chitra::ThumbImageProvider;

        // 60 tiles of 166 px: 60 * 166^2 * 4 bytes * 4/3 (aspect) * 3 viewports.
        backend.setThumbnailViewport(60, 166);
        QCOMPARE(provider->thumbnailBudget(), qint64(26453760));
        // Exact settled size (177 px, #358) uses ~38% less cache allowance than the 208 px bucket.
        backend.setThumbnailViewport(80, 208);
        QCOMPARE(provider->thumbnailBudget(), qint64(55377920));
        QVERIFY(requestImage(provider.get(), "thumb/icloud%7Cp0?r=0&px=208", QSize())->errorString().isEmpty());
        QVERIFY(provider->thumbnailCacheBytes() > 0);
        backend.setThumbnailViewport(80, 177);
        QCOMPARE(provider->thumbnailBudget(), qint64(40101120));
        QCOMPARE(provider->thumbnailCacheBytes(), qint64(0)); // 208-px bucket entries dropped on settle
        auto exactResp = requestImage(provider.get(), "thumb/icloud%7Cp0?r=0&px=177", QSize());
        QVERIFY(exactResp->errorString().isEmpty());
        std::unique_ptr<QQuickTextureFactory> exactTex(exactResp->textureFactory());
        QVERIFY(exactTex);
        QCOMPARE(qMin(exactTex->image().width(), exactTex->image().height()), 177);
        backend.setThumbnailViewport(10, 100);
        QCOMPARE(provider->thumbnailBudget(), P::kMinThumbBudgetBytes);
        backend.setThumbnailViewport(400, 1000);
        QCOMPARE(provider->thumbnailBudget(), P::kMaxThumbBudgetBytes);
        backend.setThumbnailViewport(2, 300);
        QCOMPARE(provider->thumbnailBudget(), P::kMinThumbBudgetBytes);

        // 40 thumbnails of 400x300 (480,000 B each, 19.2 MB) against the 8 MiB floor.
        for (int i = 0; i < 40; ++i) {
            auto response = requestImage(provider.get(), QString("thumb/icloud%7Cp%1?r=0").arg(i), QSize(300, 300));
            QVERIFY(response->errorString().isEmpty());
        }
        const qint64 thumbs = provider->thumbnailCacheBytes();
        QVERIFY2(thumbs <= P::kMinThumbBudgetBytes && thumbs > P::kMinThumbBudgetBytes - 480000,
                 qPrintable(QString::number(thumbs)));

        // A new tile size drops what was decoded for the old one, also under a revision that
        // is percent-encoded ("%2B" isn't read as a placeholder when the cache key is made).
        QVERIFY(requestImage(provider.get(), "thumb/icloud%7Cp1?r=a%2Bb", QSize(300, 300))->errorString().isEmpty());
        backend.setThumbnailViewport(10, 120);
        QCOMPARE(provider->thumbnailCacheBytes(), qint64(0));
        auto again = requestImage(provider.get(), "thumb/icloud%7Cp0?r=0", QSize(120, 120));
        QVERIFY(provider->thumbnailCacheBytes() > 0);

        // Viewer images go into their own cache, emptied when the viewer closes.
        backend.openViewer(0);
        auto display = requestImage(provider.get(), "display/icloud%7Cp0?r=0", QSize(2560, 2560));
        QVERIFY(display->errorString().isEmpty());
        QCOMPARE(provider->displayCacheBytes(), qint64(400 * 300 * 4));
        const qint64 thumbsBefore = provider->thumbnailCacheBytes();
        backend.closeViewer();
        QCOMPARE(provider->displayCacheBytes(), qint64(0));
        QCOMPARE(provider->thumbnailCacheBytes(), thumbsBefore);

        // Hidden window.
        backend.releaseMemory();
        QCOMPARE(provider->memoryCacheBytes(), qint64(0));
    }

    // Q53 (#545): at 4K (3840x2160), the display cache keeps both full-size 16:9 (3840x2160,
    // 31.6 MiB) and 4:3 (4032x3024 decoded to cover -> 3840x2880, 42.2 MiB) photos, while
    // rejecting images above half the budget and emptying on close.
    void displayCacheKeepsFullSize4KPhotos() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString widePath = dir.filePath("wide4k.png");
        const QString fourthreePath = dir.filePath("fourthree4k.png");
        const QString hugePath = dir.filePath("huge.png");
        QVERIFY(writeTestImage(widePath, Qt::darkBlue, 3840, 2160));
        QVERIFY(writeTestImage(fourthreePath, Qt::darkGreen, 4032, 3024));
        QVERIFY(writeTestImage(hugePath, Qt::darkRed, 4096, 3200)); // 50 MiB > 48 MiB per-image cap
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            auto makeAsset = [](const char *id, int w, int h, qint64 ts) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString::fromLatin1(id);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = ts;
                a.width = w;
                a.height = h;
                return a;
            };
            QVERIFY(fixtures::seedAssets(
                db, "icloud",
                {makeAsset("w4k", 3840, 2160, 1772366403000LL),
                 makeAsset("f4k", 4032, 3024, 1772366402000LL),
                 makeAsset("huge", 4096, 3200, 1772366401000LL)},
                {{"w4k", widePath}, {"f4k", fourthreePath}, {"huge", hugePath}}));
        }

        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), 3);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        const QSize viewer4k(3840, 2160);
        const qint64 wideBytes = qint64(3840) * 2160 * 4;
        const qint64 fourthreeBytes = qint64(3840) * 2880 * 4;

        // One photo by its key: a viewer on the grid would read f4k ahead on its own, and what
        // is in the cache when would depend on which thread got there first.
        backend.openViewerForKeys({"icloud|w4k"});
        auto rWide = requestImage(provider.get(), "display/icloud%7Cw4k?r=0", viewer4k);
        QVERIFY(rWide->errorString().isEmpty());
        QCOMPARE(rWide->textureFactory()->textureSize(), QSize(3840, 2160));
        QCOMPARE(provider->displayCacheBytes(), wideBytes);

        auto r43 = requestImage(provider.get(), "display/icloud%7Cf4k?r=0", viewer4k);
        QVERIFY(r43->errorString().isEmpty());
        QCOMPARE(r43->textureFactory()->textureSize(), QSize(3840, 2880));
        QCOMPARE(provider->displayCacheBytes(), wideBytes + fourthreeBytes);

        // Over half the 96 MiB display budget (48 MiB) is still skipped so it won't evict the rest.
        auto rHuge = requestImage(provider.get(), "display/icloud%7Chuge?r=0", QSize(4096, 3200));
        QVERIFY(rHuge->errorString().isEmpty());
        QCOMPARE(provider->displayCacheBytes(), wideBytes + fourthreeBytes);

        backend.closeViewer();
        QCOMPARE(provider->displayCacheBytes(), qint64(0));

        // Closed while a photo is still being decoded: it is delivered, but not kept behind the
        // grid, where nothing would drop it until the viewer next closes.
        backend.openViewerForKeys({"icloud|f4k"});
        std::unique_ptr<QQuickImageResponse> late(provider->requestImageResponse("display/icloud%7Cf4k?r=0", viewer4k));
        QSignalSpy lateFinished(late.get(), &QQuickImageResponse::finished);
        backend.closeViewer();
        QVERIFY(!lateFinished.isEmpty() || lateFinished.wait(30000));
        QVERIFY(late->errorString().isEmpty());
        QCOMPARE(late->textureFactory()->textureSize(), QSize(3840, 2880));
        QCOMPARE(provider->displayCacheBytes(), qint64(0));
    }

    // F1.2: once the viewer settles, it reads the next and previous photos ahead, in the
    // order it steps through (library, album or filtered view), so
    // stepping onto one shows it from memory. Videos are skipped; a neighbour not on
    // disk is asked of the sidecar at normal priority, and the read-ahead never cancels.
    void viewerPrefetchesItsNeighbours() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        const QString cacheRoot = QDir(dir.filePath("cache")).absolutePath();
        // p0 newest. p3 is a video and p6-p8 have nothing on disk; p1, p4, p5 and p9 are
        // favorites; the album holds p0, p2, p4, p5, p7 and p9.
        const auto colorOf = [](int i) { return QColor::fromHsv(i * 36, 220, 230); };
        const auto onDisk = [](int i) { return i != 3 && (i < 6 || i > 8); };
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 10; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("p%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL - i * 1000;
                a.width = 400;
                a.height = 300;
                if (i == 3)
                    a.flags |= chitra::FlagVideo;
                if (i == 1 || i == 4 || i == 5 || i == 9)
                    a.flags |= chitra::FlagFavorite;
                if (onDisk(i)) {
                    const QString png = dir.filePath(a.assetId + ".png");
                    QVERIFY(writeTestImage(png, colorOf(i), 400, 300));
                    files.insert(a.assetId, png);
                }
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, files));
            QVERIFY(db.upsertAlbum({"icloud", "alb", "PrimarySync", "album", "Trip", "", 0, true, "p0", 6}));
            QVERIFY(db.replaceAlbumAssets("icloud", "alb", {"p0", "p2", "p4", "p5", "p7", "p9"}));
        }

        const QString logPath = dir.filePath("sidecar_cmds.jsonl");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "log_path = ") + QJsonDocument(QJsonArray{logPath}).toJson(QJsonDocument::Compact).mid(1).chopped(1) + QByteArray("\n"
            "def emit(o): sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
            "for raw in sys.stdin:\n"
            "    msg = json.loads(raw)\n"
            "    with open(log_path, 'a') as f: f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'sync_start':\n"
            "        emit({'event': 'catalog_batch', 'deleted': 1})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), 10);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        // The viewer asks for its photo at the window's size; the read-ahead follows it.
        const QSize viewSize(200, 150);
        const qint64 imageBytes = 200 * 150 * 4;
        const auto displayId = [](int i) { return QString("display/icloud%7Cp%1?r=0").arg(i); };
        const auto showCurrent = [&] {
            const QString current = backend.viewerAsset().value("assetId").toString();
            auto response = requestImage(provider.get(), displayId(current.mid(1).toInt()), viewSize);
            QVERIFY(response->errorString().isEmpty());
        };
        // Which photos are in memory: each display file on disk turns black, so only a
        // photo read ahead still comes back in its own color.
        const auto displayFile = [&](int i) {
            return QDir(cacheRoot).filePath(chitra::CacheManager::shardedRelPath(
                chitra::CacheTier::Display, QString("icloud|p%1").arg(i), "png"));
        };
        const auto near = [](const QColor &a, const QColor &b) {
            return qAbs(a.red() - b.red()) <= 2 && qAbs(a.green() - b.green()) <= 2 && qAbs(a.blue() - b.blue()) <= 2;
        };
        const auto checkPrefetched = [&](const QList<int> &ahead, const QList<int> &notAhead) {
            // The photo on screen and the neighbours read ahead.
            QTRY_COMPARE(provider->displayCacheBytes(), imageBytes * (1 + ahead.size()));
            for (int i = 0; i < 10; ++i) {
                if (onDisk(i))
                    QVERIFY(writeTestImage(displayFile(i), Qt::black, 400, 300));
            }
            for (int i : ahead) {
                auto response = requestImage(provider.get(), displayId(i), viewSize);
                QVERIFY(response->errorString().isEmpty());
                const QImage img = response->textureFactory()->image();
                QCOMPARE(img.size(), viewSize);
                QVERIFY2(near(img.pixelColor(100, 75), colorOf(i)), qPrintable(QString("p%1 was not read ahead").arg(i)));
            }
            for (int i : notAhead) {
                auto response = requestImage(provider.get(), displayId(i), viewSize);
                QVERIFY(response->errorString().isEmpty());
                QVERIFY2(near(response->textureFactory()->image().pixelColor(100, 75), Qt::black),
                         qPrintable(QString("p%1 was read ahead").arg(i)));
            }
            for (int i = 0; i < 10; ++i) {
                if (onDisk(i))
                    QVERIFY(writeTestImage(displayFile(i), colorOf(i), 400, 300));
            }
        };
        const auto logged = [&] {
            QList<QJsonObject> out;
            QFile f(logPath);
            if (f.open(QIODevice::ReadOnly)) {
                for (const QByteArray &line : f.readAll().split('\n')) {
                    if (!line.trimmed().isEmpty())
                        out.push_back(QJsonDocument::fromJson(line).object());
                }
            }
            return out;
        };
        // "fetch display p8 normal", "cancel display p8", ... in the order sent.
        const auto commands = [&](const QString &tier, int from = 0) {
            QStringList out;
            const QList<QJsonObject> all = logged();
            for (int n = from; n < all.size(); ++n) {
                const QJsonObject &m = all.at(n);
                const QString cmd = m.value("cmd").toString();
                if ((cmd != "fetch_assets" && cmd != "cancel_fetches") || m.value("tier").toString() != tier)
                    continue;
                QStringList ids;
                for (const QJsonValue &id : m.value("asset_ids").toArray())
                    ids.push_back(id.toString());
                out.push_back(QString("%1 %2 %3 %4").arg(cmd == "fetch_assets" ? "fetch" : "cancel",
                                                          m.value("tier").toString(), ids.join(','),
                                                          m.value("priority").toString()).trimmed());
            }
            return out;
        };

        // Library order: p1's neighbours p2 and p0, and nothing farther.
        QVERIFY(!backend.viewerReadAheadPending());
        backend.openViewer(1);
        QVERIFY(backend.viewerReadAheadPending()); // the bench waits for this before it steps (#379)
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        QTRY_VERIFY(!backend.viewerReadAheadPending());
        QCOMPARE(provider->displayCacheBytes(), 3 * imageBytes);
        checkPrefetched({2, 0}, {4, 5});
        if (QTest::currentTestFailed())
            return;
        backend.closeViewer();
        // p2's next is p3, a video: only p1 is read ahead.
        backend.openViewer(2);
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        checkPrefetched({1}, {0, 4});
        if (QTest::currentTestFailed())
            return;

        // Five quick steps (a held arrow key) read ahead only where they stop: p7, whose
        // neighbours p8 and p6 are fetched after the photo on screen. Jumping away, stepping
        // and closing cancel none of them: they download behind everything the user waits
        // for, and a step onto one asks for it at high priority.
        const auto displayCommands = [&](int from) { return commands("display", from); };
        const int mark = logged().size();
        for (int n = 0; n < 5; ++n)
            backend.stepViewer(1);
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QString("p7"));
        QStringList expected = {"fetch display p3 high", "fetch display p4 high", "fetch display p5 high",
                                "fetch display p6 high", "fetch display p7 high",
                                "fetch display p8 normal", "fetch display p6 normal"};
        QTRY_COMPARE(displayCommands(mark), expected);
        backend.openViewer(0); // p1, its only neighbour, is on disk
        expected += "fetch display p0 high";
        QTRY_COMPARE(displayCommands(mark), expected);
        backend.openViewer(7);
        expected += QStringList{"fetch display p7 high", "fetch display p8 normal", "fetch display p6 normal"};
        QTRY_COMPARE(displayCommands(mark), expected);
        backend.stepViewer(1); // p8: p9 is on disk, p7 isn't
        expected += QStringList{"fetch display p8 high", "fetch display p7 normal"};
        QTRY_COMPARE(displayCommands(mark), expected);
        // A read-ahead download still on its way to the sidecar when the viewer closes is
        // dropped. With no events run, the pool's request for p6 waits until after the close.
        chitra::LightAsset p6;
        p6.sourceId = "icloud";
        p6.assetId = "p6";
        provider->prefetchDisplay("image://chitra/display/icloud%7Cp8?r=0", {{"image://chitra/display/icloud%7Cp6?r=0", p6}});
        QThread::msleep(200);
        backend.closeViewer();
        QCOMPARE(provider->displayCacheBytes(), qint64(0));
        QTest::qWait(300); // past the settle delay: nothing more is asked for
        QCOMPARE(displayCommands(mark), expected);

        // An album steps through its own photos: p0, p2, p4, p5, p7, p9.
        backend.openAlbum("icloud", "alb");
        QTRY_COMPARE(backend.totalCount(), 6);
        backend.openViewer(2);
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QString("p4"));
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        checkPrefetched({5, 2}, {0, 1});
        if (QTest::currentTestFailed())
            return;
        backend.closeViewer();

        // So does a filtered view: the favorites p1, p4, p5 and p9.
        backend.setView("favorites");
        QTRY_COMPARE(backend.totalCount(), 4);
        backend.openViewer(1);
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QString("p4"));
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        checkPrefetched({5, 1}, {9, 2});
        if (QTest::currentTestFailed())
            return;
        backend.closeViewer();

        // A Places list is not read ahead: it keeps copies of its photos, and the URLs the
        // viewer asks for them by, from when it opened, so a sync since could leave old
        // pixels in memory under them.
        backend.openViewerForKeys({"icloud|p9", "icloud|p0", "icloud|p5", "icloud|p2"}, 1);
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QString("p0"));
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        QTest::qWait(300); // past the settle delay
        checkPrefetched({}, {9, 5});
        if (QTest::currentTestFailed())
            return;
        backend.closeViewer();

        // Hiding the window drops the pair, and nothing is read ahead while it is hidden,
        // even when a sync replaces the photo on screen. p7's neighbours p8 and p6 and p7's
        // replacement's are not on disk, so any read-ahead would fetch them.
        backend.setView("all");
        QTRY_COMPARE(backend.totalCount(), 10);
        const int hiddenMark = logged().size();
        backend.openViewer(7);
        backend.releaseMemory();
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'p7';"));
        backend.refreshNow();
        QTRY_VERIFY(backend.viewerAsset().value("assetId").toString() != "p7");
        QTest::qWait(300); // past the settle delay
        for (const QString &command : displayCommands(hiddenMark))
            QVERIFY2(!command.endsWith(" normal"), qPrintable(command));
        QCOMPARE(provider->displayCacheBytes(), qint64(0));
        backend.closeViewer();

        // A sync that empties the view closes the viewer by itself, and its decoded
        // images go with it, as when the user closes it.
        backend.openAlbum("icloud", "alb");
        QTRY_COMPARE(backend.totalCount(), 5); // p7 is gone
        backend.openViewer(2);
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        QTRY_COMPARE(provider->displayCacheBytes(), 3 * imageBytes);
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(fixtures::seedAssets(db, "icloud", {}));
        }
        backend.refreshNow();
        QTRY_VERIFY(!backend.viewerOpen());
        QCOMPARE(provider->displayCacheBytes(), qint64(0));

        // The video was never read ahead: its data only when it was on screen, its still never.
        for (const QString &command : commands("video"))
            QVERIFY2(command.endsWith(" high") || command.startsWith("cancel"), qPrintable(command));
        QVERIFY(!commands("display").contains("fetch display p3 normal"));
    }

    // F1.2: with images so big that only two fit in the viewer cache, the read-ahead
    // keeps the photo the user is stepping towards beside the one on screen, and doesn't
    // read the one behind, which would push either out of memory.
    void viewerReadAheadKeepsThePhotoOnScreenWhenImagesAreLarge() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QSize big(3840, 2880); // 42.2 MiB decoded: under half the 96 MiB cache
        // b4 is a little taller, so the cache's size tells whether it is in memory.
        const auto sizeOf = [&](int i) { return i == 4 ? QSize(3840, 2890) : big; };
        const auto colorOf = [](int i) { return QColor::fromHsv(i * 60, 220, 230); };
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 5; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("b%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL - i * 1000;
                a.width = sizeOf(i).width();
                a.height = sizeOf(i).height();
                const QString png = dir.filePath(a.assetId + ".png");
                QVERIFY(writeTestImage(png, colorOf(i), a.width, a.height));
                files.insert(a.assetId, png);
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, files));
        }
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), 5);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        const qint64 imageBytes = qint64(big.width()) * big.height() * 4;
        QVERIFY(3 * imageBytes > chitra::ThumbImageProvider::kDisplayBudgetBytes);

        backend.openViewer(2);
        QVERIFY(requestImage(provider.get(), "display/icloud%7Cb2?r=0", big)->errorString().isEmpty());
        QTRY_COMPARE(provider->displayCacheBytes(), 2 * imageBytes);
        // b3 is the one read ahead: its file on disk, here turned black, isn't read again.
        const auto paintDisplayFile = [&](int i, const QColor &color) {
            return writeTestImage(QDir(dir.filePath("cache")).filePath(chitra::CacheManager::shardedRelPath(
                                      chitra::CacheTier::Display, QString("icloud|b%1").arg(i), "png")),
                                  color, sizeOf(i).width(), sizeOf(i).height());
        };
        QVERIFY(paintDisplayFile(3, Qt::black));
        backend.stepViewer(1);
        auto next = requestImage(provider.get(), "display/icloud%7Cb3?r=0", big);
        QCOMPARE(next->textureFactory()->image().pixelColor(10, 10).rgb(), colorOf(3).rgb());
        // Stepping forward, b4 comes in beside b3 and takes the place of b2, the one behind,
        // which isn't read back (that would push b3 or b4 out).
        const qint64 b4Bytes = qint64(sizeOf(4).width()) * sizeOf(4).height() * 4;
        QTRY_COMPARE(provider->displayCacheBytes(), imageBytes + b4Bytes);
        QVERIFY(paintDisplayFile(4, Qt::black));
        QVERIFY(paintDisplayFile(2, Qt::black));
        auto ahead = requestImage(provider.get(), "display/icloud%7Cb4?r=0", big);
        QCOMPARE(ahead->textureFactory()->image().pixelColor(10, 10).rgb(), colorOf(4).rgb());
        auto behind = requestImage(provider.get(), "display/icloud%7Cb2?r=0", big);
        QCOMPARE(behind->textureFactory()->image().pixelColor(10, 10).rgb(), QColor(Qt::black).rgb());
        backend.closeViewer();
    }

    // F1.2: signed out, a neighbour not on disk can't download. The read-ahead is only a
    // guess, so it asks for nothing and logs no failure (the log keeps 200 lines).
    // A slideshow reads its own next photo ahead, at the screen's size: the viewer's
    // read-ahead of both neighbours would only download and decode more.
    void slideshowLeavesTheViewersReadAheadOff() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 4; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("s%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL - i * 1000;
                a.width = 400;
                a.height = 300;
                assets.push_back(a);
            }
            const QString png = dir.filePath("s1.png"); // only s1 is on disk
            QVERIFY(writeTestImage(png, Qt::red, 400, 300));
            files.insert("s1", png);
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, files));
        }
        const QString logPath = dir.filePath("sidecar_cmds.jsonl");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "log_path = ") + QJsonDocument(QJsonArray{logPath}).toJson(QJsonDocument::Compact).mid(1).chopped(1) + QByteArray("\n"
            "def emit(o): sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
            "for raw in sys.stdin:\n"
            "    msg = json.loads(raw)\n"
            "    with open(log_path, 'a') as f: f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), 4);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        const auto fetched = [&](const char *assetId) {
            QFile log(logPath);
            if (!log.open(QIODevice::ReadOnly))
                return false;
            for (const QByteArray &line : log.readAll().split('\n')) {
                const QJsonObject msg = QJsonDocument::fromJson(line).object();
                if (msg.value("cmd") == "fetch_assets" && msg.value("tier") == "display"
                    && msg.value("asset_ids").toArray().contains(QString::fromLatin1(assetId)))
                    return true;
            }
            return false;
        };

        // The viewer on s1, then a slideshow from it: s0 and s2 are not read ahead.
        backend.openViewer(1);
        backend.startSlideshow();
        QVERIFY(backend.slideshowRunning());
        QVERIFY(requestImage(provider.get(), "display/icloud%7Cs1?r=0", QSize(200, 150))->errorString().isEmpty());
        QTest::qWait(300); // past the settle delay
        QVERIFY(!fetched("s0") && !fetched("s2"));

        // The slideshow moves the viewer on to s2, which it fetches; s3 is not read ahead.
        backend.stepViewer(1);
        QTRY_VERIFY(fetched("s2"));
        QTest::qWait(300);
        QVERIFY(!fetched("s3"));

        // Without a slideshow, a step reads the neighbours ahead (the control).
        backend.stopSlideshow();
        backend.stepViewer(-1);
        QVERIFY(requestImage(provider.get(), "display/icloud%7Cs1?r=0", QSize(200, 150))->errorString().isEmpty());
        QTRY_VERIFY(fetched("s0"));
    }

    void viewerReadAheadStaysQuietWhenNothingCanDownload() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 2; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("q%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL - i * 1000;
                a.width = 400;
                a.height = 300;
                assets.push_back(a);
            }
            const QString png = dir.filePath("q0.png"); // q1 has nothing on disk
            QVERIFY(writeTestImage(png, Qt::red, 400, 300));
            files.insert("q0", png);
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, files));
        }
        const QString logPath = dir.filePath("sidecar_cmds.jsonl");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "log_path = ") + QJsonDocument(QJsonArray{logPath}).toJson(QJsonDocument::Compact).mid(1).chopped(1) + QByteArray("\n"
            "def emit(o): sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
            "for raw in sys.stdin:\n"
            "    msg = json.loads(raw)\n"
            "    with open(log_path, 'a') as f: f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'needs_login', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), 2);
        QTRY_COMPARE(backend.authState(), QString("needs_login"));
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        backend.openViewer(0);
        QVERIFY(requestImage(provider.get(), "display/icloud%7Cq0?r=0", QSize(200, 150))->errorString().isEmpty());
        QTest::qWait(300); // past the settle delay
        QVERIFY2(!backend.debugLogs().join('\n').contains("icloud|q1"), qPrintable(backend.debugLogs().join('\n')));
        QFile log(logPath);
        QVERIFY(!log.open(QIODevice::ReadOnly) || !log.readAll().contains("fetch_assets"));
        backend.closeViewer();
    }

    // F0.8c: once the heap has no room, blocks of 64 KiB and up get their own mapping
    // (and go back to the OS when freed) instead of growing the heap, even after a big
    // block was freed, which raises glibc's default threshold. Checked in a fresh
    // process (see allocatorProbe above), with and without the tuning.
    void allocatorGivesLargeBlocksTheirOwnMapping() {
#if defined(__SANITIZE_ADDRESS__)
        QSKIP("AddressSanitizer replaces malloc, so glibc's mmap threshold doesn't apply");
#endif
        auto run = [](const char *mode) {
            QProcess child;
            auto env = QProcessEnvironment::systemEnvironment();
            env.insert("CHITRA_TEST_ALLOCATOR_PROBE", mode);
            child.setProcessEnvironment(env);
            child.start(QCoreApplication::applicationFilePath(), {"-silent"});
            child.waitForFinished(10000);
            return child.exitCode();
        };
        QCOMPARE(run("tuned"), 0);   // the 4 MiB block was mmapped
        QCOMPARE(run("default"), 1); // without tuning it grew the heap: the probe discriminates
    }

    void cacheManagerVideoTierSharesOriginalsLruBudget() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 350);

        const QString thumb = cache.storeBytes("k_thumb", chitra::CacheTier::Thumb, "jpg", QByteArray(500, 'T'));
        QVERIFY(QFileInfo::exists(thumb));
        const QString vid1 = cache.storeBytes("icloud|v1", chitra::CacheTier::Video, "mp4", QByteArray(200, 'V'));
        QVERIFY(vid1.contains("/videos/"));
        QVERIFY(QFileInfo::exists(vid1));
        QCOMPARE(cache.originalsTierBytes(), 200);

        QTest::qWait(5);
        const QString vid2 = cache.storeBytes("icloud|v2", chitra::CacheTier::Video, "mov", QByteArray(200, 'M'));
        QVERIFY(QFileInfo::exists(vid2));
        // vid1 should be evicted to keep Tier 2 (Display + Original + Video) <= 350, while Thumb stays pinned.
        QVERIFY(!QFileInfo::exists(vid1));
        QVERIFY(QFileInfo::exists(thumb));
        QCOMPARE(cache.originalsTierBytes(), 200);
        // Diagnostics and the cache limit count videos with the tier they are evicted from.
        const auto usage = chitra::ThumbnailCap::measure(dir.filePath("catalog.db"));
        QVERIFY(usage.ok);
        QCOMPARE(usage.originalsBytes, 200);
        QCOMPARE(usage.thumbBytes, 500);

        // clearOriginalsTier removes Video tier entries too, while keeping Thumb pinned.
        QCOMPARE(cache.clearOriginalsTier(), 1);
        QVERIFY(!QFileInfo::exists(vid2));
        QVERIFY(QFileInfo::exists(thumb));
        QCOMPARE(cache.originalsTierBytes(), 0);
    }

    void backendStreamsMediumVideoAndFallsBackWithoutStaleEvents() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud", "{}", 0, 0}));
            chitra::LightAsset asset;
            asset.sourceId = "icloud";
            asset.assetId = "stream-video";
            asset.filename = "SYNTHETIC.MOV";
            asset.flags = chitra::FlagVideo;
            asset.captureEpochMs = 1796800004000LL;
            asset.localDay = 20261209;
            asset.width = 640;
            asset.height = 480;
            QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
        }
        const QString fake = dir.filePath("stream-sidecar");
        QVERIFY(write(fake, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache = Path(args[args.index('--cache-dir') + 1])\n"
            "def emit(obj): print(json.dumps(obj), flush=True)\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello': emit({'event': 'hello', 'video_streaming': True})\n"
            "    elif cmd == 'auth_resume': emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'open_video':\n"
            "        rid = msg['request_id']\n"
            "        emit({'event': 'video_stream_ready', 'asset_id': msg['asset_id'], 'request_id': rid - 1, 'url': 'http://127.0.0.1:9/stale'})\n"
            "        emit({'event': 'video_stream_ready', 'asset_id': msg['asset_id'], 'request_id': rid, 'url': 'http://127.0.0.1:9/medium'})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'video':\n"
            "        target = cache / 'videos/test.mp4'\n"
            "        target.parent.mkdir(parents=True, exist_ok=True)\n"
            "        target.write_bytes(b'synthetic-video')\n"
            "        emit({'event': 'asset_ready', 'asset_id': 'stream-video', 'tier': 'video', 'rel_path': 'videos/test.mp4'})\n"
            "    elif cmd == 'shutdown': break\n")));
        QVERIFY(QFile::setPermissions(fake, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fake);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        QTRY_COMPARE(backend.viewerMediaUrl(), QString("http://127.0.0.1:9/medium"));
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(!QFileInfo::exists(dir.filePath("cache/videos/test.mp4")));
        backend.fallbackViewerStream();
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QVERIFY(QFileInfo::exists(dir.filePath("cache/videos/test.mp4")));
        backend.closeViewer();
        QVERIFY(backend.viewerMediaUrl().isEmpty());
    }

    // The sidecar finishes the real download behind the stream while the clip plays: the player
    // keeps its source (changing it restarts playback), and the next open plays the cached file.
    void finishedStreamDownloadKeepsPlayingAndIsCachedForNextOpen() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud", "{}", 0, 0}));
            chitra::LightAsset asset;
            asset.sourceId = "icloud";
            asset.assetId = "stream-video";
            asset.filename = "SYNTHETIC.MOV";
            asset.flags = chitra::FlagVideo;
            asset.captureEpochMs = 1796800004000LL;
            asset.localDay = 20261209;
            asset.width = 640;
            asset.height = 480;
            QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
        }
        const QString commands = dir.filePath("commands.log");
        const QString fake = dir.filePath("stream-sidecar");
        QVERIFY(write(fake, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache = Path(args[args.index('--cache-dir') + 1])\n"
            "log = Path('") + commands.toUtf8() + QByteArray("')\n"
            "marker = False\n"
            "def emit(obj): print(json.dumps(obj), flush=True)\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    with log.open('a') as f: f.write(str(cmd) + '\\n')\n"
            "    if cmd == 'hello': emit({'event': 'hello', 'video_streaming': True})\n"
            "    elif cmd == 'auth_resume': emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'open_video':\n"
            "        emit({'event': 'video_stream_ready', 'asset_id': msg['asset_id'], 'request_id': msg['request_id'], 'url': 'http://127.0.0.1:9/medium'})\n"
            "        target = cache / 'videos/test.mp4'\n"
            "        target.parent.mkdir(parents=True, exist_ok=True)\n"
            "        target.write_bytes(b'synthetic-video')\n"
            "        emit({'event': 'asset_ready', 'asset_id': msg['asset_id'], 'tier': 'video', 'rel_path': 'videos/test.mp4'})\n"
            // Events are handled in order: once this marker shows, asset_ready has been handled.
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 7, 'total': 7})\n"
            "        marker = True\n"
            // Reports the open_video count seen so far, after every command sent before it.
            "    elif cmd == 'sync_start' and marker:\n"
            "        n = sum(1 for l in log.read_text().split() if l == 'open_video')\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 100 + n, 'total': 100 + n})\n"
            "    elif cmd == 'shutdown': break\n")));
        QVERIFY(QFile::setPermissions(fake, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fake);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        QTRY_COMPARE(backend.viewerMediaUrl(), QString("http://127.0.0.1:9/medium"));
        QTRY_COMPARE(backend.syncSynced(), 7);
        QCOMPARE(backend.viewerMediaUrl(), QString("http://127.0.0.1:9/medium"));
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(QFileInfo::exists(dir.filePath("cache/videos/test.mp4")));

        backend.closeViewer();
        backend.openViewer(0);
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QVERIFY(backend.viewerMediaUrl().endsWith("videos/test.mp4"));
        // Commands reach the sidecar in order: its reply to this one reports how many
        // open_video commands preceded it (101 = just the first open).
        backend.refreshNow();
        QTRY_COMPARE(backend.syncSynced(), 101);
    }

    // A fake sidecar that streams "stream-video" from a loopback URL. `after` is Python run after
    // video_stream_ready, in `open_video`: it may write the cache file, emit asset_ready, sign
    // the session out or exit. Every close_video is answered with sync_progress 200 + the number
    // of close_video commands seen so far, so a test can count them.
    static QString writeStreamSidecar(const QTemporaryDir &dir, const QByteArray &after) {
        const QString fake = dir.filePath("stream-sidecar");
        QByteArray body(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache = Path(args[args.index('--cache-dir') + 1])\n"
            "closes = 0\n"
            "def emit(obj): print(json.dumps(obj), flush=True)\n"
            "def finish_download(asset_id):\n"
            "    target = cache / 'videos/test.mp4'\n"
            "    target.parent.mkdir(parents=True, exist_ok=True)\n"
            "    target.write_bytes(b'synthetic-video')\n"
            "    emit({'event': 'asset_ready', 'asset_id': asset_id, 'tier': 'video', 'rel_path': 'videos/test.mp4'})\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello': emit({'event': 'hello', 'video_streaming': True})\n"
            "    elif cmd == 'auth_resume': emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'open_video':\n"
            "        emit({'event': 'video_stream_ready', 'asset_id': msg['asset_id'], 'request_id': msg['request_id'], 'url': 'http://127.0.0.1:9/medium'})\n");
        body += after;
        body += "    elif cmd == 'close_video':\n"
                "        closes += 1\n"
                "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 200 + closes, 'total': 200 + closes})\n"
                "    elif cmd == 'shutdown': break\n";
        write(fake, body);
        QFile::setPermissions(fake, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        return standIn(fake);
    }

    static void seedStreamVideo(const QTemporaryDir &dir) {
        QVERIFY(QDir(dir.path()).mkpath("data"));
        chitra::CatalogDb db(dir.filePath("data/catalog.db"));
        QVERIFY(db.open());
        QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud", "{}", 0, 0}));
        chitra::LightAsset asset;
        asset.sourceId = "icloud";
        asset.assetId = "stream-video";
        asset.filename = "SYNTHETIC.MOV";
        asset.flags = chitra::FlagVideo;
        asset.captureEpochMs = 1796800004000LL;
        asset.localDay = 20261209;
        asset.width = 640;
        asset.height = 480;
        QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
    }

    // Signing out ends downloads that are still pending, but a stream whose download has
    // finished is playing a cached file: it keeps playing, and closing the viewer still
    // releases the sidecar's listener.
    void finishedStreamKeepsPlayingWhenSignedOut() {
        QTemporaryDir dir;
        seedStreamVideo(dir);
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = writeStreamSidecar(dir, QByteArray(
            "        finish_download(msg['asset_id'])\n"
            "        emit({'event': 'auth_state', 'state': 'needs_login', 'hint': ''})\n"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        // Same pipe, in order: the sign-out is handled after the stream and its asset_ready.
        QTRY_COMPARE(backend.authState(), QString("needs_login"));
        QCOMPARE(backend.viewerMediaUrl(), QString("http://127.0.0.1:9/medium"));
        QVERIFY(backend.viewerMediaError().isEmpty());
        QVERIFY(!backend.viewerMediaLoading());
        backend.closeViewer(); // sends close_video: exactly one in total, answered with 201
        QTRY_COMPARE(backend.syncSynced(), 201);
    }

    // The same sign-out while the download is still pending cancels the stream and shows an error.
    void unfinishedStreamStopsWhenSignedOut() {
        QTemporaryDir dir;
        seedStreamVideo(dir);
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = writeStreamSidecar(dir, QByteArray(
            "        emit({'event': 'auth_state', 'state': 'needs_login', 'hint': ''})\n"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        QTRY_COMPARE(backend.authState(), QString("needs_login"));
        QVERIFY(!backend.viewerMediaError().isEmpty());
        QTRY_COMPARE(backend.syncSynced(), 201); // the stream was cancelled: one close_video
    }

    // If the sidecar goes away after the download finished, the viewer plays the cached file
    // (from the start: the player's source changes) instead of going blank with an error.
    void finishedStreamSwitchesToCachedFileWhenSidecarStops() {
        QTemporaryDir dir;
        seedStreamVideo(dir);
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = writeStreamSidecar(dir, QByteArray(
            "        finish_download(msg['asset_id'])\n"
            "        sys.exit(0)\n"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QVERIFY(backend.viewerMediaUrl().endsWith("videos/test.mp4"));
        QVERIFY(backend.viewerMediaError().isEmpty());
        QVERIFY(!backend.viewerMediaLoading());
    }

    // Which viewport thumbnails are still missing is decided on m_ioPool (#338): the cache
    // and catalog lookups never run on the GUI thread, the same uncached thumbnails are
    // requested, and a viewport replaced while a lookup is in flight is never requested.
    void viewportThumbLookupRunsOffTheGuiThread() {
        ViewportThumbFixture fx;
        std::atomic<int> guiCalls{0}, poolCalls{0};
        QThread *gui = QThread::currentThread();
        fx.opts.onViewportThumbLookup = [&] { ++(QThread::currentThread() == gui ? guiCalls : poolCalls); };
        chitra::Backend backend(fx.opts, &fx.picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        const int rows = backend.rowModel()->rowCount();
        backend.prioritizeViewport(0, rows - 1);
        QTRY_VERIFY(!fx.thumbRequests().isEmpty());
        // Newest first; p3 already has its thumbnail, so it is not requested.
        QCOMPARE(fx.thumbRequests(), (QList<QStringList>{{"p6", "p5", "p4", "p2", "p1"}}));
        QCOMPARE(guiCalls.load(), 0);
        QCOMPARE(poolCalls.load(), 1);
    }

    void viewportThumbLookupDropsSupersededViewports() {
        ViewportThumbFixture fx;
        QSemaphore entered, release;
        std::atomic<int> lookups{0};
        std::atomic<bool> hold{true};
        QThread *gui = QThread::currentThread();
        fx.opts.onViewportThumbLookup = [&] {
            ++lookups;
            if (hold && QThread::currentThread() != gui) { // keep a lookup in flight while later viewports are asked for
                entered.release();
                release.tryAcquire(1, 10000);
            }
        };
        chitra::Backend backend(fx.opts, &fx.picker);
        // Never leave the worker parked if an assertion below fails: ~Backend waits for it.
        const auto unpark = qScopeGuard([&] { hold = false; release.release(); });
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        const int rows = backend.rowModel()->rowCount();
        QCOMPARE(rows, 12); // six days: a header and a photo row each, newest first
        backend.prioritizeViewport(0, 1);
        QVERIFY(entered.tryAcquire(1, 10000));
        backend.prioritizeViewport(2, 3); // waits behind the running lookup ...
        backend.prioritizeViewport(rows - 2, rows - 1); // ... and is replaced before it starts
        hold = false;
        release.release();
        QTRY_VERIFY(!fx.thumbRequests().isEmpty());
        // Only the last viewport (the oldest day, p1) went out; the first was dropped, the middle never looked up.
        QCOMPARE(fx.thumbRequests(), (QList<QStringList>{{"p1"}}));
        QCOMPARE(lookups.load(), 2);
        // Opening the viewer drops a lookup in flight: hold one, open the viewer, release it.
        // The next request (p1 again) is then the second thumbnail fetch the sidecar sees, so
        // the held viewport's photos were never requested.
        hold = true;
        backend.prioritizeViewport(0, 1);
        QVERIFY(entered.tryAcquire(1, 10000));
        backend.openViewer(0);
        hold = false;
        release.release();
        QTRY_VERIFY(!backend.viewportLookupPending());
        backend.prioritizeViewport(rows - 2, rows - 1);
        QTRY_COMPARE(fx.thumbRequests().size(), 2);
        QCOMPARE(fx.thumbRequests().last(), (QStringList{"p1"}));
    }

    // Exports and cache eviction share m_ioPool; they must not hold back the visible thumbnails.
    void viewportThumbLookupIgnoresBusyIoPool() {
        ViewportThumbFixture fx;
        QSemaphore started, release;
        fx.opts.onIoPool = [&](QThreadPool *pool) {
            for (int i = 0; i < pool->maxThreadCount(); ++i)
                pool->start([&] { started.release(); release.tryAcquire(1, 20000); });
        };
        chitra::Backend backend(fx.opts, &fx.picker);
        const auto unpark = qScopeGuard([&] { release.release(8); });
        QVERIFY(started.tryAcquire(2, 10000)); // both workers are held
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);
        QTRY_COMPARE(fx.thumbRequests(), (QList<QStringList>{{"p6", "p5", "p4", "p2", "p1"}}));
    }

    // Signing out stops the sidecar's work; a lookup begun before must not queue the old
    // viewport's photos afterwards.
    void viewportThumbLookupDroppedBySignOut() {
        ViewportThumbFixture fx;
        QSemaphore entered, release;
        std::atomic<bool> hold{true};
        QThread *gui = QThread::currentThread();
        fx.opts.onViewportThumbLookup = [&] {
            if (hold && QThread::currentThread() != gui) {
                entered.release();
                release.tryAcquire(1, 10000);
            }
        };
        chitra::Backend backend(fx.opts, &fx.picker);
        const auto unpark = qScopeGuard([&] { hold = false; release.release(); });
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);
        QVERIFY(entered.tryAcquire(1, 10000));
        backend.signOut();
        hold = false;
        release.release();
        QTRY_VERIFY(!backend.viewportLookupPending());
        // A second sign_out is written after anything the first lookup could have sent.
        backend.signOut();
        QTRY_VERIFY(readFile(fx.logPath()).count("\"sign_out\"") >= 2);
        QVERIFY(fx.thumbRequests().isEmpty());
    }

    // The grid is hidden in Years and Months: a lookup in flight there is for nobody.
    void viewportThumbLookupDroppedByYearsView() {
        ViewportThumbFixture fx;
        QSemaphore entered, release;
        std::atomic<bool> hold{true};
        QThread *gui = QThread::currentThread();
        fx.opts.onViewportThumbLookup = [&] {
            if (hold && QThread::currentThread() != gui) {
                entered.release();
                release.tryAcquire(1, 10000);
            }
        };
        chitra::Backend backend(fx.opts, &fx.picker);
        const auto unpark = qScopeGuard([&] { hold = false; release.release(); });
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);
        QVERIFY(entered.tryAcquire(1, 10000));
        backend.setGridGranularity("years");
        hold = false;
        release.release();
        QTRY_VERIFY(!backend.viewportLookupPending());
        backend.signOut(); // ordered marker after anything the lookup could have sent
        QTRY_VERIFY(readFile(fx.logPath()).contains("\"sign_out\""));
        QVERIFY(fx.thumbRequests().isEmpty());
    }

    void backendVideoAndLivePhotoViewerLifecycle() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        QVERIFY(QDir(dir.path()).mkpath("cache"));
        QVERIFY(QDir(dir.path()).mkpath("files"));

        // A video and a Live Photo (still + companion clip) that are already downloaded.
        const QString cachedVidFile = dir.filePath("files/clip.mp4");
        const QString cachedLiveImg = dir.filePath("files/IMG_1001.png");
        QVERIFY(write(cachedVidFile, "fake-cached-mp4"));
        QVERIFY(writeTestImage(cachedLiveImg, Qt::darkCyan, 64, 48));
        QString cachedVidPath, cachedLiveMov;

        // Seed iCloud videos and Live Photos: two still to download, two already cached.
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo icloud{"icloud", "icloud", "iCloud Photos", "{}", 0, 0};
            QVERIFY(db.upsertSource(icloud));

            chitra::LightAsset cloudVid;
            cloudVid.sourceId = "icloud";
            cloudVid.assetId = "vid-cloud";
            cloudVid.filename = "CLOUD.MOV";
            cloudVid.captureEpochMs = 1760000004000LL;
            cloudVid.localDay = 20251009;
            cloudVid.originalChecksum = "orig_vid_cs";
            cloudVid.flags = chitra::FlagVideo;

            chitra::LightAsset cloudLive;
            cloudLive.sourceId = "icloud";
            cloudLive.assetId = "live-cloud";
            cloudLive.filename = "LIVE.HEIC";
            cloudLive.captureEpochMs = 1760000003000LL;
            cloudLive.localDay = 20251009;
            cloudLive.flags = chitra::FlagLivePhoto;

            chitra::LightAsset cachedVid;
            cachedVid.sourceId = "icloud";
            cachedVid.assetId = "vid-cached";
            cachedVid.filename = "clip.mp4";
            cachedVid.captureEpochMs = 1760000002000LL;
            cachedVid.localDay = 20251009;
            cachedVid.flags = chitra::FlagVideo;

            chitra::LightAsset cachedLive;
            cachedLive.sourceId = "icloud";
            cachedLive.assetId = "live-cached";
            cachedLive.filename = "IMG_1001.png";
            cachedLive.captureEpochMs = 1760000001000LL;
            cachedLive.localDay = 20251009;
            cachedLive.flags = chitra::FlagLivePhoto;

            QVERIFY(fixtures::seedAssets(db, "icloud", {cloudVid, cloudLive, cachedVid, cachedLive},
                                         {{"vid-cached", cachedVidFile}, {"live-cached", cachedLiveImg}}));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            cachedVidPath = cache.lookupPath(cachedVid.compositeKey(), chitra::CacheTier::Video, false);
            cachedLiveMov = cache.storeBytes(cachedLive.compositeKey(), chitra::CacheTier::Video, "mov", "fake-live-mov");
            QVERIFY(!cachedVidPath.isEmpty() && !cachedLiveMov.isEmpty());

            // The fixture helper leaves is_live_photo at 0.
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open(dir.filePath("data/catalog.db").toUtf8().constData(), &raw), SQLITE_OK);
            QCOMPARE(sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id IN ('live-cloud', 'live-cached');",
                                  nullptr, nullptr, nullptr), SQLITE_OK);
            sqlite3_close(raw);
        }

        // Fake sidecar: fails first video fetch for vid-cloud, succeeds on retry; succeeds for live-cloud;
        // logs every command so we can verify cancel_fetches(tier="video") too.
        const QString cmdLogPath = dir.filePath("sidecar_cmds.jsonl");
        const QString fakeSync = dir.filePath("fake-sync");
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "log_path = Path(") + QByteArray("\"" + cmdLogPath.toUtf8() + "\"") + QByteArray(")\n"
            "vid_attempts = 0\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    with open(log_path, 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        tier = msg.get('tier')\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            if tier == 'video' and aid == 'vid-cloud':\n"
            "                vid_attempts += 1\n"
            "                if vid_attempts == 1:\n"
            "                    emit({'event': 'asset_failed', 'asset_id': aid, 'tier': 'video', 'reason': 'Transient CDN error'})\n"
            "                else:\n"
            "                    emit({'event': 'asset_progress', 'asset_id': aid, 'tier': 'video', 'received': 5242880, 'total': 10485760})\n"
            "                    rel = 'videos/aa/bb/vid-cloud.mp4'\n"
            "                    p = cache_dir / rel\n"
            "                    p.parent.mkdir(parents=True, exist_ok=True)\n"
            "                    p.write_bytes(b'fake-mp4-data')\n"
            "                    emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'video', 'cache_key': 'icloud|vid-cloud', 'rel_path': rel})\n"
            "            elif tier == 'video' and aid == 'live-cloud':\n"
            "                rel = 'videos/cc/dd/live-cloud.mov'\n"
            "                p = cache_dir / rel\n"
            "                p.parent.mkdir(parents=True, exist_ok=True)\n"
            "                p.write_bytes(b'fake-live-mov')\n"
            "                emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'video', 'cache_key': 'icloud|live-cloud', 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n");
        QVERIFY(write(fakeSync, script));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 4);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        // Prioritize grid viewport thumbs first, then open viewer -> stale viewport thumbs are cancelled.
        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);
        // The cache check runs off the GUI thread, so the thumbnails are requested a moment later.
        QTRY_VERIFY(QFileInfo::exists(cmdLogPath));
        QTRY_VERIFY(readFile(cmdLogPath).contains("\"tier\": \"thumb\""));

        // 1. Open iCloud video (index 0): fails first attempt -> viewerMediaError set; retry -> succeeds!
        backend.openViewer(0);
        QTRY_COMPARE(backend.viewerMediaError(), QString("Transient CDN error"));
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaUrl().isEmpty());

        QTRY_VERIFY(QFileInfo::exists(cmdLogPath));
        {
            QFile logFile(cmdLogPath);
            QVERIFY(logFile.open(QIODevice::ReadOnly));
            const QByteArray logged = logFile.readAll();
            QVERIFY2(logged.contains("\"cmd\": \"cancel_fetches\"") && logged.contains("\"tier\": \"thumb\""),
                     logged.constData());
        }

        backend.retryViewerMedia();
        QTRY_VERIFY(!backend.viewerMediaUrl().isEmpty());
        QVERIFY(backend.viewerMediaError().isEmpty());
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaUrl().endsWith("vid-cloud.mp4"));

        // 2. Step to iCloud Live Photo (index 1): stays paused until user triggers Live playback.
        backend.stepViewer(1);
        QVERIFY(!backend.viewerLivePlaying());
        QTRY_VERIFY(backend.viewerMediaUrl().endsWith("live-cloud.mov"));
        QVERIFY(!backend.viewerLivePlaying());
        backend.startLivePhotoPlayback();
        QVERIFY(backend.viewerLivePlaying());
        backend.stopLivePhotoPlayback();
        QVERIFY(!backend.viewerLivePlaying());

        // 3. Step to a downloaded video (index 2): plays its cached file immediately.
        backend.stepViewer(1);
        QTRY_COMPARE(backend.viewerMediaUrl(), QUrl::fromLocalFile(cachedVidPath).toString());
        QVERIFY(backend.viewerMediaError().isEmpty());

        // 4. Step to a downloaded Live Photo (index 3): finds its cached clip and plays on toggle.
        backend.stepViewer(1);
        QTRY_COMPARE(backend.viewerMediaUrl(), QUrl::fromLocalFile(cachedLiveMov).toString());
        QVERIFY(!backend.viewerLivePlaying());
        backend.toggleLivePhotoPlayback();
        QVERIFY(backend.viewerLivePlaying());
        backend.toggleLivePhotoPlayback();
        QVERIFY(!backend.viewerLivePlaying());

        // 5. Close viewer clears media state completely.
        backend.closeViewer();
        QVERIFY(backend.viewerMediaUrl().isEmpty());
        QVERIFY(!backend.viewerLivePlaying());
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaError().isEmpty());
    }

    // chitra-sync writes the catalog in transactions while the UI reads it. The image
    // loader's LRU touch for a viewer image is a write on the UI's shared connection: it
    // used to wait out sync's lock (up to 5 s) while holding that connection, so every
    // grid thumbnail queued behind it. Touches now skip instead of waiting, and the
    // background eviction pass waits only briefly.
    void imageLoadsNeverWaitForSyncWriteLock() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        QDir().mkpath(opts.cacheDir + "/thumbs");
        QDir().mkpath(opts.cacheDir + "/display");
        QVERIFY(writeTestImage(opts.cacheDir + "/thumbs/t1.jpg", QColor("#20a050"), 480, 360));
        QVERIFY(writeTestImage(opts.cacheDir + "/display/d1.jpg", QColor("#a05020"), 1600, 1200));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb schema(dbPath);
            QVERIFY(schema.open());
        }
        sqlite3 *sync = nullptr;
        QCOMPARE(sqlite3_open(dbPath.toUtf8().constData(), &sync), SQLITE_OK);
        auto closeSync = qScopeGuard([&sync] { sqlite3_close(sync); });
        QCOMPARE(sqlite3_exec(sync,
                              "INSERT INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms) "
                              "  VALUES ('icloud', 'icloud', 'iCloud Photos', '{}', 0);"
                              "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, "
                              "  original_checksum, thumb_checksum, medium_checksum, resources_json, is_deleted) "
                              "  VALUES ('icloud', 'm1', 'a.jpg', 'image', 1600, 1200, 'o1', 't1', '', '{}', 0);"
                              "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day) "
                              "  VALUES ('icloud', 'a1', 'PrimarySync', 'm1', 1780000000000, 20260528);"
                              "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                              "  VALUES ('t1', 'thumb', 'thumbs/t1.jpg', 1, 1), "
                              "         ('icloud|a1', 'display', 'display/d1.jpg', 1, 1);",
                              nullptr, nullptr, nullptr), SQLITE_OK);

        QThreadPool *pool = nullptr;
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), 1);
        QTRY_COMPARE(backend.thumbnailFiles(), 1); // the startup cache-limit pass has set its budget
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        // Sync holds the write lock for 1.5 s.
        QCOMPARE(sqlite3_exec(sync, "BEGIN IMMEDIATE; UPDATE assets SET added_epoch_ms = 1;", nullptr, nullptr, nullptr),
                 SQLITE_OK);
        // Each request on its own thread, as Qt's image reader thread would make it;
        // the responses move to this thread so they can be awaited and deleted here.
        auto request = [&](const QString &id, const QSize &size, QQuickImageResponse **out, double *ms) {
            QElapsedTimer t;
            t.start();
            QQuickImageResponse *r = provider->requestImageResponse(id, size);
            *ms = double(t.nsecsElapsed()) / 1e6;
            r->moveToThread(QCoreApplication::instance()->thread());
            *out = r;
        };
        QQuickImageResponse *display = nullptr, *thumb = nullptr;
        double displayMs = 0, thumbMs = 0;
        std::thread viewer(request, QStringLiteral("display/icloud%7Ca1"), QSize(2560, 2560), &display, &displayMs);
        QThread::msleep(100);
        std::thread grid(request, QStringLiteral("thumb/icloud%7Ca1"), QSize(200, 200), &thumb, &thumbMs);
        grid.join();
        QThread::msleep(1400);
        QCOMPARE(sqlite3_exec(sync, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
        viewer.join();
        std::unique_ptr<QQuickImageResponse> displayOwner(display), thumbOwner(thumb);
        QSignalSpy displayDone(display, &QQuickImageResponse::finished);
        QSignalSpy thumbDone(thumb, &QQuickImageResponse::finished);
        QVERIFY2(displayMs < 300.0 && thumbMs < 300.0,
                 qPrintable(QStringLiteral("viewer request %1 ms, grid thumbnail %2 ms").arg(displayMs).arg(thumbMs)));
        // Both images still load.
        QTRY_COMPARE(displayDone.count(), 1);
        QTRY_COMPARE(thumbDone.count(), 1);
        QVERIFY(display->errorString().isEmpty());
        QVERIFY(thumb->errorString().isEmpty());

        // The viewer's use is written on the backend's pool once sync lets go (#742). Still waiting
        // when sync takes the lock again, it would race the last eviction for the use writer.
        QVERIFY(pool->waitForDone(10000));

        // The eviction pass gives up quickly while sync writes, and evicts once it can.
        QCOMPARE(sqlite3_exec(sync, "BEGIN IMMEDIATE; UPDATE assets SET added_epoch_ms = 2;", nullptr, nullptr, nullptr),
                 SQLITE_OK);
        QElapsedTimer t;
        t.start();
        backend.cacheManager()->setOriginalsBudgetBytes(0);
        QCOMPARE(backend.cacheManager()->enforceOriginalsBudget(), 0);
        QVERIFY2(t.elapsed() < 1000, qPrintable(QStringLiteral("eviction waited %1 ms").arg(t.elapsed())));
        QVERIFY(QFile::exists(opts.cacheDir + "/display/d1.jpg"));
        QCOMPARE(sqlite3_exec(sync, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
        QCOMPARE(backend.cacheManager()->enforceOriginalsBudget(), 1);
        QVERIFY(!QFile::exists(opts.cacheDir + "/display/d1.jpg"));
        QVERIFY(QFile::exists(opts.cacheDir + "/thumbs/t1.jpg"));
    }

    // #522: copying a photo or opening a video while chitra-sync holds the write lock never
    // writes on the GUI thread. The use is still recorded, once the lock is free, and
    // eviction spares the file until then.
    void cachedFilesInUseAreRecordedOffTheGuiThread() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            // "other" isn't beside the video: the viewer reads its neighbours ahead, which is a use.
            for (const QString &id : {QString("photo"), QString("video"), QString("shown"), QString("other")}) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = id;
                a.filename = id;
                a.flags = id == "video" ? chitra::FlagVideo : chitra::FlagNone;
                a.captureEpochMs = 1760000010000LL - assets.size();
                a.localDay = 20251009;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            QVERIFY(writeTestImage(dir.filePath("photo.png"), QColor("#a05020"), 64, 48));
            chitra::CacheManager cache(&db, opts.cacheDir);
            const QByteArray png = readFile(dir.filePath("photo.png"));
            QVERIFY(!cache.storeBytes("icloud|photo", chitra::CacheTier::Display, "png", png).isEmpty());
            QVERIFY(!cache.storeBytes("icloud|other", chitra::CacheTier::Display, "png", png).isEmpty());
            QVERIFY(!cache.storeBytes("icloud|shown", chitra::CacheTier::Display, "png", png).isEmpty());
            QVERIFY(!cache.storeBytes("icloud|video", chitra::CacheTier::Video, "mp4", "clip").isEmpty());
        }
        QVERIFY(execSql(dbPath, "UPDATE cache_entries SET last_access_epoch_ms = CASE cache_key WHEN 'icloud|other' THEN 2 ELSE 1 END;"));
        const auto lastUse = [&dbPath](const QByteArray &key) {
            qint64 ms = -1;
            sqlite3 *db = nullptr;
            sqlite3_open(dbPath.toUtf8().constData(), &db);
            const QByteArray sql = "SELECT last_access_epoch_ms FROM cache_entries WHERE cache_key = 'icloud|" + key + "';";
            sqlite3_exec(db, sql.constData(), [](void *out, int, char **v, char **) {
                *static_cast<qint64 *>(out) = QByteArray(v[0]).toLongLong();
                return 0;
            }, &ms, nullptr);
            sqlite3_close(db);
            return ms;
        };

        QThreadPool *pool = nullptr;
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), 4);
        QVERIFY(pool->waitForDone(10000));

        // Every statement this thread runs on the backend's connection that isn't a read, and
        // from any thread those that record a use: the image loader's reads would wait for them.
        struct Writes {
            QThread *gui = QThread::currentThread();
            QStringList sql;
            std::atomic<int> uses{0};
        } writes;
        sqlite3 *shared = backend.database()->handle();
        sqlite3_trace_v2(shared, SQLITE_TRACE_STMT, [](unsigned, void *ctx, void *stmt, void *) {
            auto *w = static_cast<Writes *>(ctx);
            w->uses += strstr(sqlite3_sql(static_cast<sqlite3_stmt *>(stmt)), "SET last_access_epoch_ms") != nullptr;
            if (QThread::currentThread() == w->gui && !sqlite3_stmt_readonly(static_cast<sqlite3_stmt *>(stmt)))
                w->sql << QString::fromUtf8(sqlite3_sql(static_cast<sqlite3_stmt *>(stmt)));
            return 0;
        }, &writes);
        const auto untrace = qScopeGuard([&] { sqlite3_trace_v2(shared, 0, nullptr, nullptr); });

        sqlite3 *sync = nullptr;
        QCOMPARE(sqlite3_open(dbPath.toUtf8().constData(), &sync), SQLITE_OK);
        const auto closeSync = qScopeGuard([&] { sqlite3_close(sync); });
        QCOMPARE(sqlite3_exec(sync, "BEGIN IMMEDIATE; UPDATE assets SET added_epoch_ms = 1;", nullptr, nullptr, nullptr),
                 SQLITE_OK);

        backend.copyAssetToClipboard(0);
        backend.openViewer(1);
        QTRY_COMPARE(readFile(QUrl(backend.viewerMediaUrl()).toLocalFile()), QByteArray("clip"));
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied photo to clipboard")); // the right file, decoded
        const std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        const auto shown = requestImage(provider.get(), "display/icloud%7Cshown?r=0", QSize(64, 48));
        QVERIFY(shown->errorString().isEmpty());
        QCOMPARE(writes.sql, QStringList());
        QCOMPARE(lastUse("photo"), 1);
        QCOMPARE(lastUse("video"), 1);
        QCOMPARE(lastUse("shown"), 1);

        QCOMPARE(sqlite3_exec(sync, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
        QTRY_VERIFY(lastUse("photo") > 2);
        QTRY_VERIFY(lastUse("video") > 2);
        QTRY_VERIFY(lastUse("shown") > 2);
        QCOMPARE(lastUse("other"), 2);
        QCOMPARE(writes.uses.load(), 0);

        // A use whose write gave up is written by the next eviction, before it chooses: the
        // catalog has the photo as the oldest. From then on it goes like any other.
        QTRY_VERIFY(!backend.viewerReadAheadPending());
        QVERIFY(pool->waitForDone(10000));
        QVERIFY(execSql(dbPath, "UPDATE cache_entries SET last_access_epoch_ms = 1 WHERE cache_key = 'icloud|photo';"));
        chitra::CacheManager *cache = backend.cacheManager();
        cache->setUseWriteScheduler({}); // so that nothing else writes it
        const QString photo = cache->lookupPath("icloud|photo", chitra::CacheTier::Display);
        cache->setOriginalsBudgetBytes(QFileInfo(photo).size());
        QCOMPARE(cache->enforceOriginalsBudget(), 3);
        QVERIFY(QFile::exists(photo));
        QVERIFY(lastUse("photo") > 2);
        cache->setOriginalsBudgetBytes(0);
        QCOMPARE(cache->enforceOriginalsBudget(), 1);
        QVERIFY(!QFile::exists(photo));
    }

    // Uses of one file can reach the catalog out of order; the latest one counts.
    void lastUseOfACachedFileNeverGoesBack() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"));
        const QString first = cache.storeBytes("first", chitra::CacheTier::Display, "jpg", QByteArray(100, 'a'));
        const QString second = cache.storeBytes("second", chitra::CacheTier::Display, "jpg", QByteArray(100, 'b'));
        const qint64 later = QDateTime::currentMSecsSinceEpoch() + 60'000;
        QVERIFY(db.touchCacheEntry("first", chitra::CacheTier::Display, later + 2, 0));
        QVERIFY(db.touchCacheEntry("second", chitra::CacheTier::Display, later + 1, 0));
        QVERIFY(db.touchCacheEntry("first", chitra::CacheTier::Display, later, 0)); // written late
        cache.setOriginalsBudgetBytes(100);
        QCOMPARE(cache.enforceOriginalsBudget(), 1);
        QVERIFY(QFile::exists(first));
        QVERIFY(!QFile::exists(second));
    }

    // A viewer or slideshow image is the photo or nothing (#325 review): a video waiting to
    // upload, a queued file that is gone or unreadable, and a photo no longer in the catalog
    // fail at the display tier, so a slideshow skips them instead of showing a gray square.
    // Grid tiles keep their placeholder.
    void displayImagesFailRatherThanShowAPlaceholder() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(write(dir.filePath("broken.png"), "not an image"));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
        }
        QVERIFY(execSql(dbPath, ("INSERT INTO sources (source_id, kind, label) VALUES ('upload', 'upload', 'Uploads');"
                                 "INSERT INTO upload_queue (upload_id, path, state, created_ms) VALUES"
                                 " (1, '" + dir.filePath("gone.png") + "', 'queued', 1),"
                                 " (2, '" + dir.filePath("broken.png") + "', 'queued', 1),"
                                 " (3, '" + dir.filePath("clip.mov") + "', 'queued', 1);"
                                 "INSERT INTO masters (source_id, master_id, filename, item_type) VALUES"
                                 " ('upload', 'u1', 'gone.png', 'image'), ('upload', 'u2', 'broken.png', 'image'),"
                                 " ('upload', 'u3', 'clip.mov', 'video');"
                                 "INSERT INTO assets (source_id, asset_id, master_id, local_day) VALUES"
                                 " ('upload', 'u1', 'u1', 20250912), ('upload', 'u2', 'u2', 20250912),"
                                 " ('upload', 'u3', 'u3', 20250912);").toUtf8()));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        for (const char *id : {"upload%7Cu1", "upload%7Cu2", "upload%7Cu3", "icloud%7Cnever-synced"}) {
            auto display = requestImage(provider.get(), QStringLiteral("display/%1?r=0").arg(id), QSize(64, 64));
            QVERIFY2(!display->errorString().isEmpty(), id);
            QVERIFY2(!display->textureFactory(), id);
            auto thumb = requestImage(provider.get(), QStringLiteral("thumb/%1?r=0").arg(id), QSize(64, 64));
            const std::unique_ptr<QQuickTextureFactory> tile(thumb->textureFactory()); // the caller's to delete
            QVERIFY2(thumb->errorString().isEmpty() && tile, id);
        }
    }

    void mapZoomOutStopsAtOneWorldAndStillPans() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(2560, 1200, 1);
        const auto coversWidth = [&] {
            return 256.0 * std::pow(2.0, map.zoom()) >= map.viewportWidth() - 0.001;
        };
        map.zoomAt(-100, 1280, 600);
        QVERIFY(coversWidth());
        const double before = map.centerLon();
        map.panByPixels(640, 0);
        QVERIFY(std::abs(map.centerLon() - before) > 1);
        map.panByPixels(2560, 0);
        QVERIFY(std::abs(map.centerLon() - chitra::MapController::wrapLon(before - 90)) < 0.001);
        map.setCenterAndZoom(0, 0, 1.5);
        QVERIFY(coversWidth());
        map.fitAllPhotos();
        QVERIFY(coversWidth());
        map.setDisplayMetrics(3200, 1200, 1);
        QVERIFY(coversWidth());
        map.setDisplayMetrics(3840, 1600, 2);
        QVERIFY(coversWidth());
        map.zoomOut();
        QVERIFY(coversWidth());
    }

    void mapVerticalBoundsFollowViewportThroughPanZoomAndResize() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(1024, 600, 1);
        const auto worldCoversViewport = [&] {
            const double worldPx = 256.0 * std::pow(2.0, map.zoom());
            const double centerY = chitra::MapController::latToWorldY(map.centerLat()) * worldPx;
            return centerY - map.viewportHeight() / 2 >= -0.001
                && centerY + map.viewportHeight() / 2 <= worldPx + 0.001;
        };
        map.setCenterAndZoom(0, 0, 2);
        for (const double direction : {-1.0, 1.0}) {
            map.panByPixels(0, direction * 100000);
            QVERIFY(worldCoversViewport());
            const double edge = map.centerLat();
            map.panByPixels(0, direction * 100000);
            QCOMPARE(map.centerLat(), edge);
            map.zoomAt(-10, 400, 30);
            QVERIFY(worldCoversViewport());
            map.setCenterAndZoom(direction * 85, 0, 3);
            QVERIFY(worldCoversViewport());
        }
        // Portrait windows must fit vertically too, leaving no draggable blank bands.
        map.setDisplayMetrics(400, 1600, 2);
        map.zoomAt(-100, 200, 800);
        QVERIFY(worldCoversViewport());
        map.panByPixels(200, 100000);
        QVERIFY(worldCoversViewport());
        QVERIFY(std::abs(map.centerLat()) < 1e-8);
        QVERIFY(std::abs(map.centerLon()) > 1);
        map.setDisplayMetrics(400, 2400, 2);
        QVERIFY(worldCoversViewport());
        map.setDisplayMetrics(2560, 1200, 1);
        map.fitAllPhotos();
        QVERIFY(worldCoversViewport());
    }

    void mapZoomKeepsOutgoingTilesUntilReplacementIsReady() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(900, 600, 1);
        map.setCenterAndZoom(0, 0, 4.2);
        auto *model = qobject_cast<QAbstractItemModel *>(map.tileModel());
        QAbstractItemModelTester tester(model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        const auto countAtZoom = [&](int z) {
            int count = 0;
            for (int row = 0; row < model->rowCount(); ++row)
                count += model->data(model->index(row, 0), chitra::MapTileModel::ZRole).toInt() == z;
            return count;
        };
        // Initial positioning is not a zoom transition to preserve.
        QMetaObject::invokeMethod(&map, "finishTileTransition", Q_ARG(int, 4));
        const int previousCount = countAtZoom(4);
        map.zoomAt(0.4, 450, 300); // nearest tile level changes from 4 to 5
        const int retainedAt5 = countAtZoom(4);
        QVERIFY(retainedAt5 > 0);
        QVERIFY(retainedAt5 < previousCount); // off-screen pan-ring tiles are dropped
        QVERIFY(countAtZoom(5) > 0);
        map.zoomAt(1, 450, 300); // rapid input retains the same bounded fallback layer
        QCOMPARE(countAtZoom(4), retainedAt5);
        QCOMPARE(countAtZoom(5), 0);
        QVERIFY(countAtZoom(6) > 0);
        QVERIFY(QMetaObject::invokeMethod(&map, "finishTileTransition", Q_ARG(int, 5)));
        QCOMPARE(countAtZoom(4), retainedAt5); // stale completion cannot clear it
        QVERIFY(QMetaObject::invokeMethod(&map, "finishTileTransition", Q_ARG(int, 6)));
        QCOMPARE(countAtZoom(4), 0);
        map.clear();
        QCOMPARE(model->rowCount(), 0);
    }

    void mapRetainedTilesKeepDistinctWorldCopies() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(1024, 600, 1);
        map.setCenterAndZoom(0, 22, 2.51);
        map.finishTileTransition(3);
        map.zoomOut();
        auto *model = qobject_cast<QAbstractItemModel *>(map.tileModel());
        bool covered = false;
        for (int row = 0; row < model->rowCount(); ++row) {
            const auto i = model->index(row, 0);
            if (!model->data(i, chitra::MapTileModel::RetainedRole).toBool())
                continue;
            const double x = model->data(i, chitra::MapTileModel::ScreenXRole).toDouble();
            const double y = model->data(i, chitra::MapTileModel::ScreenYRole).toDouble();
            const double size = model->data(i, chitra::MapTileModel::TileSizeRole).toDouble();
            covered |= QRectF(x, y, size, size).contains(QPointF(1023, 300));
        }
        QVERIFY(covered);
    }

    // A map tile shows the best photo of its cluster, by the index and the catalog (#843), and is that photo's wherever
    // the tile stands for it. The photos in the drawer stay newest first.
    void mapTilesShowTheBestPhoto() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("m", QDate(2025, 6, 10), 1, 5);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto change = [&](int row, const char *set) {
            return execSql(dbPath, QByteArray("UPDATE assets SET ") + set + " WHERE asset_id = '" + rows[row].id.toUtf8() + "';");
        };
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 37.77, longitude = -122.41;"));
        QVERIFY(change(0, "media_kinds = 128")); // a screenshot
        QVERIFY(change(3, "latitude = 35.68, longitude = 139.69"));
        QThreadPool pool;
        chitra::MapController map(dbPath, &pool);
        map.setDisplayMetrics(900, 600, 1);
        map.setCenterAndZoom(36.0, -170.0, 2.0);
        // Each tile as "row of its cover x count, focus", by count.
        const auto tiles = [&]() -> QString {
            map.loadFromCatalog(true); // reads it again, whatever changed
            if (!QTest::qWaitFor([&] { return !map.loading(); }))
                return "still loading";
            map.setCenterAndZoom(36.0, -170.0, 2.0);
            QStringList out;
            for (const QVariantMap &tile : mapPins(map)) {
                const QString key = tile.value("pinKey").toString();
                const auto row = std::find_if(rows.cbegin(), rows.cend(), [&](const SyncRow &r) { return key == "icloud|" + r.id; });
                out << QStringLiteral("%1x%2 %3 %4").arg(row - rows.cbegin()).arg(tile.value("pinCount").toInt())
                           .arg(tile.value("focusX").toDouble()).arg(tile.value("focusY").toDouble());
            }
            out.sort();
            return out.join(", ");
        };
        QCOMPARE(tiles(), QString("1x4 0.5 0.5, 3x1 0.5 0.5")); // no index: not the screenshot
        SearchWorker worker(dir.path());
        worker.people({});
        QCOMPARE(tiles(), QString("1x4 0.5 0.5, 3x1 0.5 0.5")); // no scores
        worker.look(rows[1].id, 100);
        worker.look(rows[2].id, 0, 500, 80, 30);
        worker.look(rows[3].id, -1000, 0, 10, 100);
        QCOMPARE(tiles(), QString("2x4 0.8 0.3, 3x1 0.1 1")); // the one that shows the place

        // Selected, opened and in the drawer it is the same tile.
        const auto large = [&] {
            for (const QVariantMap &tile : mapPins(map)) {
                if (tile.value("pinCount").toInt() == 4)
                    return tile;
            }
            return QVariantMap();
        };
        const auto small = [&] {
            for (const QVariantMap &tile : mapPins(map)) {
                if (tile.value("pinCount").toInt() == 1)
                    return tile.value("clusterIndex").toInt();
            }
            return -1;
        };
        map.activateCluster(large().value("clusterIndex").toInt());
        QVERIFY(map.drawerOpen());
        QStringList drawer;
        for (const QVariant &photo : map.drawerPhotos())
            drawer << photo.toMap().value("compositeKey").toString();
        QCOMPARE(drawer, QStringList({"icloud|" + rows[0].id, "icloud|" + rows[1].id, "icloud|" + rows[2].id, "icloud|" + rows[4].id}));
        map.setCenterAndZoom(36.0, -170.0, 2.0);
        const QVariantMap selected = large();
        QVERIFY(selected.value("selected").toBool());
        QCOMPARE(selected.value("pinKey").toString(), "icloud|" + rows[2].id);
        map.closeDrawer();
        QSignalSpy opened(&map, &chitra::MapController::openViewerRequested);
        map.activateCluster(small());
        QCOMPARE(opened.count(), 1);
        QCOMPARE(opened.first().at(0).toStringList(), QStringList("icloud|" + rows[3].id));

        // Of groups that become one tile, the better cover, or the newer of equals.
        const auto merged = [&](int first, int second) {
            QVector<chitra::GeoAsset> points;
            for (int i = 0; i < 6; ++i) { // three either side of the edge of a cell, a few pixels apart
                chitra::GeoAsset point;
                point.sourceId = "icloud";
                point.assetId = QString::number(i);
                point.captureEpochMs = 1000 - i;
                point.latitude = 10;
                point.longitude = i < 3 ? -1 : 1;
                point.coverScore = qint16(i == 1 ? first : i == 4 ? second : 0);
                points << point;
            }
            map.setGeoAssetsForTest(points, false);
            map.setCenterAndZoom(10, 0, 2.0);
            const auto pins = mapPins(map);
            return pins.size() == 1 ? pins.first().value("pinKey").toString() : QString("not one tile");
        };
        QCOMPARE(merged(20, 30), QString("icloud|4"));
        QCOMPARE(merged(30, 20), QString("icloud|1"));
        QCOMPARE(merged(30, 30), QString("icloud|1"));
        QCOMPARE(merged(0, 0), QString("icloud|0"));
        pool.waitForDone();
    }

    void mapControllerProjectionClusteringZoomAndTileCache() {
        const double lat = 37.7749;
        const double lon = -122.4194;
        const double wx = chitra::MapController::lonToWorldX(lon);
        const double wy = chitra::MapController::latToWorldY(lat);
        QVERIFY(std::abs(chitra::MapController::worldXToLon(wx) - lon) < 1e-6);
        QVERIFY(std::abs(chitra::MapController::worldYToLat(wy) - lat) < 1e-6);

        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(900, 600, 1);

        QVector<chitra::GeoAsset> pts = {
            {"icloud", "sf-1", "SF1.JPG", 1780500000000LL, 37.7749, -122.4194, chitra::FlagNone},
            {"icloud", "sf-2", "SF2.JPG", 1780400000000LL, 37.7751, -122.4190, chitra::FlagNone},
            {"icloud", "sf-3", "SF3.JPG", 1780300000000LL, 37.8024, -122.4058, chitra::FlagNone},
            {"icloud", "tokyo-1", "TK1.JPG", 1780200000000LL, 35.6762, 139.6503, chitra::FlagNone},
        };
        map.setGeoAssetsForTest(pts, /*autoFit=*/false);
        map.setCenterAndZoom(36.0, -170.0, 2.0);
        QCOMPARE(map.totalGeoCount(), 4);

        QCOMPARE(mapPins(map).size(), 2);
        int sfClusterIdx = -1;
        int tokyoClusterIdx = -1;
        for (int i = 0; i < mapPins(map).size(); ++i) {
            const QVariantMap c = mapPins(map).at(i);
            if (c.value("pinCount").toInt() == 3) {
                sfClusterIdx = c.value("clusterIndex").toInt();
                QCOMPARE(c.value("pinKey").toString(), QString("icloud|sf-1"));
            } else if (c.value("pinCount").toInt() == 1) {
                tokyoClusterIdx = c.value("clusterIndex").toInt();
                QCOMPARE(c.value("pinKey").toString(), QString("icloud|tokyo-1"));
            }
        }
        QVERIFY(sfClusterIdx >= 0);
        QVERIFY(tokyoClusterIdx >= 0);

        QSignalSpy viewerSpy(&map, &chitra::MapController::openViewerRequested);
        map.activateCluster(tokyoClusterIdx);
        QCOMPARE(viewerSpy.count(), 1);
        QCOMPARE(viewerSpy.first().at(0).toStringList(), QStringList{"icloud|tokyo-1"});

        const double zoomBefore = map.zoom();
        map.activateCluster(sfClusterIdx);
        QVERIFY(map.zoom() > zoomBefore + 5.0);
        QVERIFY(map.drawerOpen());
        QCOMPARE(map.drawerPhotos().size(), 3);
        QCOMPARE(mapPins(map).size(), 2);

        viewerSpy.clear();
        map.openDrawerPhoto(1);
        QCOMPARE(viewerSpy.count(), 1);
        QCOMPARE(viewerSpy.first().at(0).toStringList(), QStringList({"icloud|sf-1", "icloud|sf-2", "icloud|sf-3"}));
        QCOMPARE(viewerSpy.first().at(1).toInt(), 1);

        // Zoom clamps at the offline basemap ceiling.
        map.setCenterAndZoom(37.7749, -122.4194, 18.0);
        QCOMPARE(map.zoom(), chitra::MapController::kMaxZoom);

        // MapTileProvider renders the bundled offline basemap asynchronously and caches in RAM.
        chitra::MapTileProvider tileProv;
        std::unique_ptr<QQuickImageResponse> baseResp(tileProv.requestImageResponse("dark/2/1/1", QSize(384, 384)));
        QSignalSpy baseDone(baseResp.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(baseDone.count(), 1);
        std::unique_ptr<QQuickTextureFactory> baseTex(baseResp->textureFactory());
        QVERIFY(baseTex != nullptr);
        const QImage baseImg = baseTex->image();
        QCOMPARE(baseImg.width(), 384);
        QCOMPARE(baseImg.height(), 384);

        // Second request for the same tile hits the in-memory cache and returns identical pixels.
        std::unique_ptr<QQuickImageResponse> cachedResp(tileProv.requestImageResponse("dark/2/1/1", QSize(384, 384)));
        QSignalSpy cachedDone(cachedResp.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(cachedDone.count(), 1);
        std::unique_ptr<QQuickTextureFactory> cachedTex(cachedResp->textureFactory());
        QVERIFY(cachedTex != nullptr);
        QCOMPARE(cachedTex->image(), baseImg);

        // Verify DPR-aware tile snapping across laptop/desktop resolutions.
        QCOMPARE(chitra::MapTileProvider::snapTilePixels(QSize(256, 256)), 256);
        QCOMPARE(chitra::MapTileProvider::snapTilePixels(QSize(384, 384)), 384);
        QCOMPARE(chitra::MapTileProvider::snapTilePixels(QSize(512, 512)), 512);
        QCOMPARE(chitra::MapTileProvider::snapTilePixels(QSize(768, 768)), 768);
        QCOMPARE(chitra::MapTileProvider::snapTilePixels(QSize(1024, 1024)), 1024);

        // Verify MapTileModel and MapLabelModel uphold Qt model contracts across pan/zoom/clear.
        map.setTileProvider(&tileProv);
        QAbstractItemModelTester tileModelTester(qobject_cast<QAbstractItemModel *>(map.tileModel()),
                                                 QAbstractItemModelTester::FailureReportingMode::Fatal);
        QAbstractItemModelTester labelModelTester(qobject_cast<QAbstractItemModel *>(map.labelModel()),
                                                  QAbstractItemModelTester::FailureReportingMode::Fatal);
        map.setCenterAndZoom(37.7749, -122.4194, 4.2);
        map.panByPixels(60.0, -40.0);
        map.zoomIn();
        QVERIFY(qobject_cast<QAbstractItemModel *>(map.tileModel())->rowCount() > 0);
        QVERIFY(qobject_cast<QAbstractItemModel *>(map.labelModel())->rowCount() > 0);

        // Places that share a name say where they are, once that is loaded.
        const auto listed = [&map](const QString &query, const QString &kind) {
            QStringList out;
            for (const QVariant &hit : map.searchPlaces(query)) {
                const QVariantMap place = hit.toMap();
                if (place["name"].toString() == query && place["kind"].toString() == kind)
                    out << place["detail"].toString();
            }
            return out;
        };
        QCOMPARE(listed("Las Vegas", "city"), QStringList({"", "", "", ""}));
        // Two cities in two states: neither may be taken for the other meanwhile.
        QCOMPARE(listed("Kansas City", "city").size(), 3);
        QSignalSpy detailsReady(&map, &chitra::MapController::placeDetailsReady);
        map.preparePlaceSearch();
        QTRY_COMPARE(detailsReady.count(), 1);
        QCOMPARE(listed("Las Vegas", "city"),
                 QStringList({"Nevada, United States", "New Mexico, United States", "Cojedes, Venezuela"}) << "Yoro, Honduras");
        QCOMPARE(listed("Monaco", "city"), QStringList("Monaco")); // not "Monaco, Monaco"
        QCOMPARE(listed("Nevada", "state"), QStringList("United States"));
        QCOMPARE(listed("Japan", "country"), QStringList(""));
        // The map data has these twice, a few km apart; only one of them is a second city.
        QCOMPARE(listed("Denpasar", "city").size(), 1);
        QCOMPARE(listed("Springfield", "city").count("Pennsylvania, United States"), 1);
        QCOMPARE(listed("Kansas City", "city"), QStringList({"Missouri, United States", "Kansas, United States"}));
        map.clear(); // leaving Places drops the outlines
        QCOMPARE(listed("Las Vegas", "city"), QStringList({"", "", "", ""}));
        map.setTileProvider(nullptr);

        std::unique_ptr<QQuickImageResponse> cancelResp(tileProv.requestImageResponse("light/2/0/0", QSize(256, 256)));
        cancelResp->cancel();
        QTest::qWait(50);
    }

    // #910: of places as good a match, those with photos come first; groups of countries are found, and a typo.
    void mapSearchKnowsThePhotosAndGroups() {
        chitra::MapTileProvider tiles;
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setTileProvider(&tiles);
        const auto first = [&](const QString &query, int most = 1) {
            QStringList out;
            for (const QVariant &hit : map.searchPlaces(query).mid(0, most)) {
                const QVariantMap place = hit.toMap();
                out << place["name"].toString() + ' ' + place["kind"].toString() + ' ' + place["detail"].toString();
            }
            return out.join(", ");
        };
        QVERIFY(!first("santa cruz").contains("California"));
        map.setGeoAssetsForTest({{"icloud", "a", "A.JPG", 1780500000000LL, 36.98, -122.03, chitra::FlagNone},
                                 {"icloud", "b", "B.JPG", 1780400000000LL, -16.85, 179.99, chitra::FlagNone}}, false);
        map.preparePlaceSearch();
        QCOMPARE(first("santa cruz"), QString("Santa Cruz city California, United States"));
        QCOMPARE(first("santa cruz", 8).count("California, United States"), 1);
        QCOMPARE(map.searchPlaces("santa cruz").size(), 8);
        // Not before a better match, wherever the photos are.
        QVERIFY(first("santa cruz de tenerife").startsWith("Santa Cruz de Tenerife "));
        // Photos read later count too, and those that went don't.
        map.setGeoAssetsForTest({{"icloud", "c", "C.JPG", 1780500000000LL, -49.0, -70.0, chitra::FlagNone}}, false);
        QCOMPARE(first("santa cruz"), QString("Santa Cruz state Argentina"));

        QCOMPARE(first("europe"), QString("Europe region "));
        QCOMPARE(first("america"), QString("Americas region "));
        const QVariantMap europe = map.searchPlaces("europe").value(0).toMap();
        map.jumpToPlace(europe["lat"].toDouble(), europe["lon"].toDouble(), europe["zoom"].toDouble());
        const QPointF london = map.toViewport(51.5, -0.13), warsaw = map.toViewport(52.2, 21.0);
        for (const QPointF &at : {london, warsaw})
            QVERIFY(QRectF(0, 0, map.viewportWidth(), map.viewportHeight()).contains(at));

        QCOMPARE(first("eurpoe"), QString("Europe region "));
        QVERIFY(first("solvng", 5).contains("Solvang"));
        QVERIFY(map.searchPlaces("solvng").size() <= 5);
        QVERIFY(map.searchPlaces("qwrtzpl").isEmpty());
        map.setTileProvider(nullptr);
    }

    // Places opens on the photos: where they are is read before they are, and until then nothing is
    // drawn. It used to draw the view it was left at and jump to the photos once all were read.
    void mapOpensWhereThePhotosAre() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("m", QDate(2025, 6, 10), 1, 3);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 37.77, longitude = -122.41;"));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 48.86, longitude = 2.35 WHERE asset_id = '" + rows[0].id.toUtf8() + "';"));
        QThreadPool pool;
        pool.setMaxThreadCount(1);
        struct View {
            double zoom, lat, lon;
            bool loading;
        };
        // Opens the map with the reading held back, does `meanwhile`, and lists the views drawn from the
        // first on. `onFirst` runs at the first of them.
        const auto open = [&](chitra::MapController &map, const std::function<void()> &meanwhile,
                              const std::function<void()> &onFirst = {}) {
            QVector<View> views;
            const auto drawn = QObject::connect(&map, &chitra::MapController::viewportChanged, [&] {
                views.push_back({map.zoom(), map.centerLat(), map.centerLon(), map.loading()});
                if (views.size() == 1 && onFirst)
                    onFirst();
            });
            QSemaphore gate;
            pool.start([&gate] { gate.acquire(); });
            map.loadFromCatalog(true);
            meanwhile();
            gate.release();
            if (!QTest::qWaitFor([&] { return !map.loading(); }))
                views.clear();
            pool.waitForDone();
            QObject::disconnect(drawn);
            return views;
        };
        const auto same = [](const View &a, const View &b) {
            return qAbs(a.zoom - b.zoom) < 1e-6 && qAbs(a.lat - b.lat) < 1e-6 && qAbs(a.lon - b.lon) < 1e-6;
        };
        const auto rowCount = [](chitra::MapController &map) {
            return qobject_cast<QAbstractItemModel *>(map.tileModel())->rowCount();
        };

        View fitted;
        {
            chitra::MapController map(dbPath, &pool);
            const auto views = open(map, [&] {
                map.setDisplayMetrics(1000, 700, 1); // the view gets its size
                QCOMPARE(rowCount(map), 0);
            });
            QVERIFY(!views.isEmpty());
            QVERIFY(views.first().loading); // before the photos are here
            for (const View &view : views)
                QVERIFY(same(view, views.first()));
            QVERIFY(rowCount(map) > 0);
            QCOMPARE(map.visiblePhotoCount(), 3);
            fitted = views.last();
            map.fitAllPhotos(); // the box in the catalog is the box around the photos
            QVERIFY(same(fitted, {map.zoom(), map.centerLat(), map.centerLon(), false}));
        }
        {   // Sized only after that: fitted to the size.
            chitra::MapController map(dbPath, &pool);
            const auto views = open(map, [&] { map.setDisplayMetrics(400, 300, 1); }, [&] { map.setDisplayMetrics(1000, 700, 1); });
            QVERIFY(!views.isEmpty());
            QVERIFY(same(views.last(), fitted));
        }
        {   // Sized only after the photos are here, as with a small library: fitted to that size too.
            // A window resized later keeps the zoom.
            chitra::MapController map(dbPath, &pool);
            QVERIFY(!open(map, [] {}).isEmpty());
            map.setDisplayMetrics(1000, 700, 1);
            QVERIFY(same(fitted, {map.zoom(), map.centerLat(), map.centerLon(), false}));
            map.setDisplayMetrics(700, 500, 1);
            QCOMPARE(map.zoom(), fitted.zoom);
        }
        {   // Moved while the photos are read: it stays there.
            chitra::MapController map(dbPath, &pool);
            const auto views = open(map, [&] { map.setDisplayMetrics(1000, 700, 1); }, [&] { map.zoomAt(2, 500, 350); });
            QVERIFY(!views.isEmpty());
            QCOMPARE(views.last().zoom, fitted.zoom + 2);
        }
        {   // Moved while nothing is shown yet: there is no view to move, so it opens as ever.
            chitra::MapController map(dbPath, &pool);
            const double zoom = map.zoom(), lon = map.centerLon();
            const auto views = open(map, [&] {
                map.setDisplayMetrics(1000, 700, 1);
                map.zoomAt(2, 100, 100);
                map.panByPixels(300, 0);
                QCOMPARE(map.zoom(), zoom);
                QCOMPARE(map.centerLon(), lon);
            });
            QVERIFY(!views.isEmpty());
            for (const View &view : views)
                QVERIFY(same(view, fitted));
        }
        {   // Sent to a place before anything is read: it stays there too.
            chitra::MapController map(dbPath, &pool);
            const auto views = open(map, [&] {
                map.setDisplayMetrics(1000, 700, 1);
                map.jumpToPlace(10, 20, 6);
            });
            QVERIFY(!views.isEmpty());
            for (const View &view : views)
                QVERIFY(same(view, {6, 10, 20, false}));
        }
        {   // A sync ends meanwhile and reads the photos anew.
            chitra::MapController map(dbPath, &pool);
            const auto views = open(map, [&] {
                map.setDisplayMetrics(1000, 700, 1);
                map.loadFromCatalog(false);
            });
            QVERIFY(!views.isEmpty());
            for (const View &view : views)
                QVERIFY(same(view, fitted));
        }
        {   // No photo has a place: the world.
            QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = NULL, longitude = NULL;"));
            chitra::MapController map(dbPath, &pool);
            for (int visit = 0; visit < 2; ++visit) { // also after a visit that ended close up
                const auto views = open(map, [&] { map.setDisplayMetrics(1000, 700, 1); });
                QVERIFY(!views.isEmpty());
                for (const View &view : views)
                    QVERIFY(same(view, {2.5, 20, 0, false}));
                QVERIFY(rowCount(map) > 0);
                map.setCenterAndZoom(48.86, 2.35, 11);
                map.clear();
            }
        }
    }

    void mapPinsMoveInPlaceAndAskForThumbnailsOnce() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(900, 600, 1);
        map.setCenterAndZoom(37, -113, 3);
        auto *model = qobject_cast<QAbstractItemModel *>(map.pinModel());
        QAbstractItemModelTester tester(model, QAbstractItemModelTester::FailureReportingMode::Fatal);
        QSignalSpy thumbs(&map, &chitra::MapController::mapThumbnailsNeeded);
        const QVector<chitra::GeoAsset> photos = {
            {"icloud", "sf", "SF.JPG", 1780500000000LL, 37.7749, -122.4194, chitra::FlagNone},
            {"icloud", "la", "LA.JPG", 1780400000000LL, 34.0522, -118.2437, chitra::FlagNone},
            {"icloud", "denver", "DENVER.JPG", 1780300000000LL, 39.7392, -104.9903, chitra::FlagVideo},
        };
        map.setGeoAssetsForTest(photos, /*autoFit=*/false);
        const auto asked = [&] {
            QStringList keys = thumbs.last().at(0).toStringList();
            keys.sort();
            return keys;
        };
        QCOMPARE(model->rowCount(), 2);
        QCOMPARE(thumbs.count(), 1);
        QCOMPARE(asked(), QStringList({"icloud|denver", "icloud|sf"}));

        QSignalSpy inserted(model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy reset(model, &QAbstractItemModel::modelReset);
        QSignalSpy changed(model, &QAbstractItemModel::dataChanged);
        const QVector<QVariantMap> before = mapPins(map);
        for (int i = 0; i < 6; ++i)
            map.panByPixels(17, -9);
        const QVector<QVariantMap> after = mapPins(map);
        QCOMPARE(changed.count(), 6);
        QCOMPARE(inserted.count() + removed.count() + reset.count(), 0);
        QCOMPARE(thumbs.count(), 1);
        QCOMPARE(after.size(), before.size());
        for (int i = 0; i < before.size(); ++i) {
            QCOMPARE(after[i]["pinKey"], before[i]["pinKey"]);
            QCOMPARE(after[i]["pinCount"], before[i]["pinCount"]);
            QVERIFY(std::abs(after[i]["screenX"].toDouble() - before[i]["screenX"].toDouble() - 6 * 17) < 0.5);
            QVERIFY(std::abs(after[i]["screenY"].toDouble() - before[i]["screenY"].toDouble() + 6 * 9) < 0.5);
        }

        // San Francisco and Los Angeles part: the pins that stay stay, and all three are asked for.
        map.setCenterAndZoom(37, -113, 5);
        QCOMPARE(model->rowCount(), 3);
        QCOMPARE(removed.count() + reset.count(), 0);
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(thumbs.count(), 2);
        QCOMPARE(asked(), QStringList({"icloud|denver", "icloud|la", "icloud|sf"}));

        // Photos read again may have lost their thumbnails since.
        map.setGeoAssetsForTest(photos, /*autoFit=*/false);
        QCOMPARE(thumbs.count(), 3);
        QCOMPARE(removed.count() + reset.count(), 0);

        map.clear();
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(map.visiblePhotoCount(), 0);
    }

    void mapPinsHoldEveryPhotoInViewOnce() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(900, 600, 1);
        constexpr double lat = 45.0, lon = 8.0, zoom = 5.0;
        constexpr int kPhotos = 400;
        // Within 200 x 125 px of the center at the first zoom, so still in view at twice the scale.
        const double worldPx = chitra::MapController::kTileSizePx * std::pow(2.0, zoom);
        std::mt19937 random(854);
        const auto within = [&](double px) { return (double(random()) / double(random.max()) * 2 - 1) * px / worldPx; };
        QVector<chitra::GeoAsset> photos;
        for (int i = 0; i < kPhotos; ++i) {
            photos.push_back({"icloud", QString("p%1").arg(i, 3, 10, QChar('0')), QString("P%1.JPG").arg(i),
                              1780500000000LL - i * 1000,
                              chitra::MapController::worldYToLat(chitra::MapController::latToWorldY(lat) + within(125)),
                              chitra::MapController::worldXToLon(chitra::MapController::lonToWorldX(lon) + within(200)),
                              chitra::FlagNone});
        }
        map.setGeoAssetsForTest(photos, /*autoFit=*/false);
        QSignalSpy viewer(&map, &chitra::MapController::openViewerRequested);

        for (const double z : {zoom, zoom + 0.55, zoom + 1.0}) {
            map.setCenterAndZoom(lat, lon, z);
            QCOMPARE(map.visiblePhotoCount(), kPhotos);
            const QVector<QVariantMap> pins = mapPins(map);
            QVERIFY(pins.size() > 5);
            QSet<QString> seen;
            int total = 0;
            for (const QVariantMap &pin : pins) {
                const int count = pin["pinCount"].toInt();
                const QString key = pin["pinKey"].toString();
                total += count;
                QVERIFY(count <= 160); // what the drawer lists at most
                QStringList listed;
                map.activateCluster(pin["clusterIndex"].toInt());
                if (count == 1) {
                    listed << viewer.last().at(0).toStringList().at(viewer.last().at(1).toInt());
                } else {
                    const QVariantList drawer = map.drawerPhotos();
                    for (const QVariant &photo : drawer)
                        listed << photo.toMap()["compositeKey"].toString();
                }
                QCOMPARE(listed.size(), count);
                QCOMPARE(key, *std::min_element(listed.cbegin(), listed.cend())); // named newest first
                for (const QString &photo : std::as_const(listed)) {
                    QVERIFY2(!seen.contains(photo), qPrintable(photo + " is in two pins"));
                    seen.insert(photo);
                }
                map.closeDrawer();
                map.setCenterAndZoom(lat, lon, z); // a pin's click zooms to its photos
            }
            QCOMPARE(total, kPhotos);
            QCOMPARE(seen.size(), kPhotos);
        }
    }

    // A pin outlives a reload of the photos, so its picture's address changes with every load: an
    // edited photo's new thumbnail is then loaded without the pin being rebuilt. The map asks again
    // when its one ask for a set of pins could not be served.
    void mapPinsLoadTheirPicturesAgainAfterAReloadAndAskAgain() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(900, 600, 1);
        map.setCenterAndZoom(37, -113, 5);
        QSignalSpy thumbs(&map, &chitra::MapController::mapThumbnailsNeeded);
        // iCloud's names for photos have "+" and "/" in them.
        QVector<chitra::GeoAsset> photos = {
            {"icloud", "sf", "SF.JPG", 1780500000000LL, 37.7749, -122.4194, chitra::FlagNone},
            {"icloud", "den+ver/1", "DENVER.JPG", 1780300000000LL, 39.7392, -104.9903, chitra::FlagNone}};
        map.setGeoAssetsForTest(photos, /*autoFit=*/false);
        const auto urls = [&] {
            QMap<QString, QString> out;
            for (const QVariantMap &pin : mapPins(map))
                out.insert(pin["pinKey"].toString(), pin["coverThumbUrl"].toString());
            return out;
        };
        QCOMPARE(urls(), (QMap<QString, QString>{{"icloud|den+ver/1", "image://chitra/thumb/icloud%7Cden%2Bver%2F1?c=1"},
                                                 {"icloud|sf", "image://chitra/thumb/icloud%7Csf?c=1"}}));
        map.panByPixels(40, 12);
        QCOMPARE(urls().value("icloud|sf"), QString("image://chitra/thumb/icloud%7Csf?c=1")); // not on a move

        auto *model = qobject_cast<QAbstractItemModel *>(map.pinModel());
        QSignalSpy inserted(model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy reset(model, &QAbstractItemModel::modelReset);
        QSignalSpy changed(model, &QAbstractItemModel::dataChanged);
        photos[0].look.focusX = 80; // its faces were found meanwhile
        photos[0].look.focusY = 30;
        map.setGeoAssetsForTest(photos, /*autoFit=*/false);
        QCOMPARE(urls().value("icloud|sf"), QString("image://chitra/thumb/icloud%7Csf?c=2"));
        QCOMPARE(inserted.count() + removed.count() + reset.count(), 0);
        // The pin's item hears of everything that can change: what it shows is bound to the roles.
        QVERIFY(changed.count() > 0);
        const QList<int> told = changed.last().at(2).value<QList<int>>();
        const QHash<int, QByteArray> names = model->roleNames();
        for (auto it = names.cbegin(); it != names.cend(); ++it)
            QVERIFY2(it.value() == "pinKey" || told.contains(it.key()), it.value().constData());
        for (const QVariantMap &pin : mapPins(map)) {
            if (pin["pinKey"].toString() == "icloud|sf")
                QCOMPARE(QPointF(pin["focusX"].toDouble(), pin["focusY"].toDouble()), QPointF(0.8, 0.3));
        }

        const int asked = thumbs.count();
        map.panByPixels(40, 12);
        QCOMPARE(thumbs.count(), asked);
        map.requestThumbnailsAgain();
        QCOMPARE(thumbs.count(), asked + 1);
        QCOMPARE(thumbs.last().at(0).toStringList().size(), 2);
    }

    // Photos of one grid square lie mostly outside the view, so the place their pin stands at is
    // outside too. The one that is in view still has to be on a pin.
    void mapPinStaysForAPhotoJustInsideTheEdge() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(900, 600, 1);
        constexpr double zoom = 5.0;
        const double worldPx = chitra::MapController::kTileSizePx * std::pow(2.0, zoom);
        const int grid = int(std::round(worldPx / chitra::MapController::kClusterCellPx));
        const double cellLeft = 55.0 / grid; // a square the row through the equator crosses in its middle
        const auto at = [&](int i, double part) {
            return chitra::GeoAsset{"icloud", QString("p%1").arg(i, 2, 10, QChar('0')), "P.JPG", 1780500000000LL - i,
                                    0.0, chitra::MapController::worldXToLon(cellLeft + part / grid), chitra::FlagNone};
        };
        QVector<chitra::GeoAsset> photos{at(0, 0.97)};
        for (int i = 1; i <= 20; ++i)
            photos.push_back(at(i, 0.01));
        map.setGeoAssetsForTest(photos, /*autoFit=*/false);
        // The square's left side 64 px outside the view: one photo about 8 px inside, twenty outside.
        map.setCenterAndZoom(0, chitra::MapController::worldXToLon(cellLeft + (450.0 + 64.0) / worldPx), zoom);
        QCOMPARE(map.visiblePhotoCount(), 1);
        const QVector<QVariantMap> pins = mapPins(map);
        QCOMPARE(pins.size(), 1);
        QCOMPARE(pins[0]["pinCount"].toInt(), 21);
        QCOMPARE(pins[0]["pinKey"].toString(), QString("icloud|p00"));
        QVERIFY(pins[0]["screenX"].toDouble() < -56.0); // where the old margin dropped it
    }

    // The grid is only built around the view and then reused, across the date line too. A map that
    // was moved in many steps has to look like one that was opened right there.
    void mapPinsAreTheSameHoweverTheViewGotThere() {
        constexpr double kWidth = 900, kHeight = 600;
        QTemporaryDir dir;
        const QString db = dir.filePath("catalog.db");
        std::mt19937 random(854);
        const auto around = [&](double middle, double spread) {
            return middle + (double(random()) / double(random.max()) * 2 - 1) * spread;
        };
        QVector<chitra::GeoAsset> photos;
        QVector<QPointF> world;
        const auto add = [&](int count, double lat, double latSpread, double lonSpread) {
            for (int i = 0; i < count; ++i) {
                const int id = int(photos.size());
                const double photoLat = around(lat, latSpread);
                const double photoLon = chitra::MapController::wrapLon(around(180, lonSpread));
                photos.push_back({"icloud", QString("p%1").arg(id), QString("P%1.JPG").arg(id),
                                  1780500000000LL - id * 1000, photoLat, photoLon, chitra::FlagNone});
                world.push_back({chitra::MapController::lonToWorldX(photoLon),
                                 chitra::MapController::latToWorldY(photoLat)});
            }
        };
        add(1500, 0, 84, 180);   // all over the world
        add(1200, 25, 30, 40);   // and thicker the nearer the date line, for the closer zooms
        add(1200, 30, 1.5, 2.5);
        add(300, 30.2, 0.05, 0.08);

        chitra::MapController walked(db, nullptr);
        walked.setDisplayMetrics(kWidth, kHeight, 1);
        walked.setGeoAssetsForTest(photos, /*autoFit=*/false);

        const auto byKey = [](chitra::MapController &map) {
            QMap<QString, QVariantMap> pins;
            for (const QVariantMap &pin : mapPins(map))
                pins.insert(pin["pinKey"].toString(), pin);
            return pins;
        };
        const auto compare = [&] {
            chitra::MapController fresh(db, nullptr);
            fresh.setDisplayMetrics(kWidth, kHeight, 1);
            fresh.setCenterAndZoom(walked.centerLat(), walked.centerLon(), walked.zoom());
            fresh.setGeoAssetsForTest(photos, /*autoFit=*/false);

            const double worldPx = chitra::MapController::kTileSizePx * std::pow(2.0, walked.zoom());
            const double centerX = chitra::MapController::lonToWorldX(walked.centerLon());
            const double centerY = chitra::MapController::latToWorldY(walked.centerLat());
            int inView = 0;
            for (const QPointF &at : std::as_const(world)) {
                double dx = at.x() - centerX;
                dx -= std::round(dx); // the nearest copy of the world
                inView += std::abs(dx) * worldPx <= kWidth / 2
                    && std::abs(at.y() - centerY) * worldPx <= kHeight / 2;
            }
            QVERIFY(inView > 0);
            QCOMPARE(walked.visiblePhotoCount(), inView);
            QCOMPARE(fresh.visiblePhotoCount(), inView);

            const QMap<QString, QVariantMap> pins = byKey(walked), expected = byKey(fresh);
            QCOMPARE(pins.keys(), expected.keys());
            for (auto it = pins.cbegin(); it != pins.cend(); ++it) {
                const QVariantMap &other = expected[it.key()];
                QCOMPARE(it.value()["pinCount"], other["pinCount"]);
                QVERIFY(std::abs(it.value()["screenX"].toDouble() - other["screenX"].toDouble()) < 0.01);
                QVERIFY(std::abs(it.value()["screenY"].toDouble() - other["screenY"].toDouble()) < 0.01);
            }
        };

        struct Walk { double zoom, lat, lon; };
        for (const Walk &walk : {Walk{2.0, 10, 100}, Walk{5.3, 30, 155}, Walk{10.0, 30, 178.6}}) {
            walked.setCenterAndZoom(walk.lat, walk.lon, walk.zoom);
            int crossings = 0;
            const auto step = [&](const auto &move) {
                const double before = walked.centerLon();
                move();
                crossings += before > 90 && walked.centerLon() < -90;
                compare();
                if (QTest::currentTestFailed())
                    qWarning("at zoom %f, lat %f, lon %f", walked.zoom(), walked.centerLat(), walked.centerLon());
                return !QTest::currentTestFailed();
            };
            for (int i = 0; i < 24; ++i) { // east
                if (!step([&] { walked.panByPixels(-83.7, 0); }))
                    return;
            }
            QVERIFY(crossings >= 1);
            for (int i = 0; i < 12; ++i) { // back west, where the photos are thick
                if (!step([&] { walked.panByPixels(91.3, 0); }))
                    return;
            }
            for (int i = 0; i < 24; ++i) { // north, then south past the start
                if (!step([&] { walked.panByPixels(0, i < 8 ? 71.9 : -71.9); }))
                    return;
            }
            for (const double delta : {0.3, 0.3, 0.45, -0.2, -0.6, -0.7, 0.15}) {
                if (!step([&] { walked.zoomAt(delta, 310, 170); }) || !step([&] { walked.panByPixels(-47.1, 38.3); }))
                    return;
            }
        }

        // A pin lists its own photos, though most of the library is outside the grid now.
        for (const QVariantMap &pin : mapPins(walked)) {
            const int count = pin["pinCount"].toInt();
            if (count < 2 || count > 160)
                continue;
            walked.activateCluster(pin["clusterIndex"].toInt());
            QCOMPARE(walked.drawerPhotos().size(), count);
            QCOMPARE(walked.drawerPhotos().first().toMap()["compositeKey"], pin["pinKey"]);
            return;
        }
        QFAIL("No pin with several photos to open");
    }

    // The button that opens it says how many photos are in view.
    void mapDrawerOfVisiblePhotosListsWhatIsInView() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(900, 600, 1);
        map.setCenterAndZoom(0, 0, 5);
        const double worldPx = chitra::MapController::kTileSizePx * std::pow(2.0, 5);
        const auto at = [&](const QString &id, double x, double y) {
            return chitra::GeoAsset{"icloud", id, id + ".JPG", 1780500000000LL,
                                    chitra::MapController::worldYToLat(0.5 + (y - 300) / worldPx),
                                    chitra::MapController::worldXToLon(0.5 + (x - 450) / worldPx), chitra::FlagNone};
        };
        map.setGeoAssetsForTest({at("left", -20, 300), at("in-1", 100, 100), at("in-2", 450, 300),
                                 at("in-3", 895, 595), at("below", 450, 640), at("far", 450, 2000)},
                                /*autoFit=*/false);
        QCOMPARE(map.visiblePhotoCount(), 3);
        map.openVisiblePhotosDrawer();
        QStringList listed;
        const QVariantList drawer = map.drawerPhotos();
        for (const QVariant &photo : drawer)
            listed << photo.toMap()["compositeKey"].toString();
        QCOMPARE(listed, QStringList({"icloud|in-1", "icloud|in-2", "icloud|in-3"}));
        QVERIFY2(map.drawerTitle().contains("3"), qPrintable(map.drawerTitle()));

        // A pin may stick into the view when its photo is just outside: nothing to list then.
        map.closeDrawer();
        map.setGeoAssetsForTest({at("left", -20, 300)}, /*autoFit=*/false);
        QCOMPARE(mapPins(map).size(), 1);
        QCOMPARE(map.visiblePhotoCount(), 0);
        map.openVisiblePhotosDrawer();
        QVERIFY(!map.drawerOpen());
    }

    // The tiles in view are drawn before the ring kept around the view and before another level's,
    // whatever order they were asked for in: the ring's top row used to come first (#855).
    void mapTilesInViewAreDrawnFirst() {
        QSemaphore gate; // outlives the provider, whose threads wait on it
        chitra::MapTileProvider provider;
        provider.setViewFocus(4, 8.5, 5.5, 1.0, 1.0); // tiles 7..9 by 4..6 are in view
        QVERIFY(provider.renderPriority(4, 8, 5) > provider.renderPriority(4, 7, 5)); // from the middle out
        QCOMPARE(provider.renderPriority(4, 7, 5), provider.renderPriority(4, 9, 5));
        QVERIFY(provider.renderPriority(4, 7, 5) > provider.renderPriority(4, 7, 4)); // beside it before corner to corner
        QVERIFY(provider.renderPriority(4, 7, 4) > provider.renderPriority(4, 6, 5)); // then the ring
        QVERIFY(provider.renderPriority(4, 10, 5) > provider.renderPriority(4, 12, 5));
        QVERIFY(provider.renderPriority(4, 12, 5) > provider.renderPriority(3, 4, 2)); // another level last
        provider.setViewFocus(4, 0.2, 5.5, 1.0, 1.0); // the short way around the world
        QVERIFY(provider.renderPriority(4, 15, 5) > provider.renderPriority(4, 2, 5));
        provider.setViewFocus(4, 8.1, 5.1, 1.0, 1.0); // off the middle of a tile: the nearer of its neighbors
        QVERIFY(provider.renderPriority(4, 8, 5) > provider.renderPriority(4, 7, 4));
        QVERIFY(provider.renderPriority(4, 7, 4) > provider.renderPriority(4, 9, 6));
        provider.setViewFocus(4, 8.5, 5.5, 1.0, 1.0);

        // One thread, held until everything is asked for: tiles are then finished in the order they
        // are taken.
        QThreadPool *pool = provider.renderPool();
        pool->setMaxThreadCount(1);
        pool->start([&gate] { gate.acquire(); });
        auto open = qScopeGuard([&gate] { gate.release(); });
        std::vector<std::unique_ptr<QQuickImageResponse>> responses;
        QStringList order;
        const auto ask = [&](const QString &id) {
            responses.emplace_back(provider.requestImageResponse(id, QSize(256, 256)));
            QObject::connect(responses.back().get(), &QQuickImageResponse::finished, [&order, id] { order << id; });
        };
        const auto tiles = [](int z, int x0, int x1, int y0, int y1) {
            QStringList ids;
            for (int y = y0; y <= y1; ++y) {
                for (int x = x0; x <= x1; ++x)
                    ids << QStringLiteral("dark/%1/%2/%3").arg(z).arg(x).arg(y);
            }
            return ids;
        };
        const QStringList otherLevel = tiles(3, 2, 4, 3, 3);
        const QStringList far = tiles(4, 0, 9, 9, 12);
        const QStringList firstView = tiles(4, 7, 9, 4, 6);
        for (const QString &id : otherLevel + far + firstView)
            ask(id);
        // The map moves before a thread is free: what is in view by then comes first, though it was
        // asked for as part of the ring, and the view it left waits with the rest.
        provider.setViewFocus(4, 3.5, 10.5, 1.0, 1.0);
        const QStringList nowInView = tiles(4, 2, 4, 9, 11);
        open.dismiss();
        gate.release();
        QTRY_COMPARE_WITH_TIMEOUT(int(order.size()), int(responses.size()), 60000);
        QCOMPARE(order.first(), QString("dark/4/3/10")); // the middle of the view
        QStringList first = order.mid(0, nowInView.size()), expected = nowInView;
        first.sort();
        expected.sort();
        QVERIFY2(first == expected, qPrintable(order.join(' ')));
        QStringList last = order.mid(order.size() - otherLevel.size());
        last.sort();
        QVERIFY2(last == otherLevel, qPrintable(order.join(' ')));
        // Nearer the view before farther from it.
        QVERIFY2(order.indexOf("dark/4/5/10") < order.indexOf("dark/4/8/5"), qPrintable(order.join(' ')));
    }

    // A tile whose image went away before a thread was free is not drawn. One asked for again
    // meanwhile is.
    void mapTilesNoLongerWantedAreNotDrawn() {
        QSemaphore gate; // outlives the provider, whose threads wait on it
        chitra::MapTileProvider provider;
        QThreadPool *pool = provider.renderPool();
        pool->setMaxThreadCount(1);
        const auto hold = [&] { pool->start([&gate] { gate.acquire(); }); };
        auto open = qScopeGuard([&gate] { gate.release(); });
        const QSize size(256, 256);
        const auto ask = [&](const char *id) {
            return std::unique_ptr<QQuickImageResponse>(provider.requestImageResponse(QString::fromLatin1(id), size));
        };
        hold();
        auto dropped = ask("dark/4/8/5");
        auto again = ask("dark/4/9/5");
        auto kept = ask("dark/4/7/5");
        QSignalSpy keptDone(kept.get(), &QQuickImageResponse::finished);
        dropped->cancel();
        again->cancel();
        again = ask("dark/4/9/5");
        QSignalSpy againDone(again.get(), &QQuickImageResponse::finished);
        gate.release();
        QTRY_COMPARE_WITH_TIMEOUT(againDone.count(), 1, 30000);
        QTRY_COMPARE_WITH_TIMEOUT(keptDone.count(), 1, 30000);
        std::unique_ptr<QQuickTextureFactory> drawn(again->textureFactory());
        QVERIFY(drawn);
        QCOMPARE(drawn->image().size(), size);
        QCOMPARE(drawn->image().pixelColor(128, 128).alpha(), 255);
        QVERIFY(pool->waitForDone(30000));

        // Asked for now, a tile that was drawn comes from memory at once, and the dropped one has
        // to wait for a thread.
        hold();
        auto late = ask("dark/4/8/5");
        QSignalSpy lateDone(late.get(), &QQuickImageResponse::finished);
        auto cached = ask("dark/4/9/5");
        QSignalSpy cachedDone(cached.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(cachedDone.count(), 1);
        QCOMPARE(lateDone.count(), 0);
        gate.release();
        QTRY_COMPARE_WITH_TIMEOUT(lateDone.count(), 1, 30000);
        open.dismiss();
    }

    void mapRetainedTilesStayWithinViewportAndCacheBudgetIsBounded() {
        // CPU tile cache scales to ~1.5 physical viewports and clamps to [12 MiB, 48 MiB].
        chitra::MapTileProvider provider;
        QCOMPARE(provider.memCacheBudget(), chitra::MapTileProvider::kDefaultMemCacheBytes);
        provider.setViewportPixels(800, 600);
        QCOMPARE(provider.memCacheBudget(), chitra::MapTileProvider::kMinMemCacheBytes);
        provider.setViewportPixels(2304, 1440);
        QCOMPARE(provider.memCacheBudget(), (2304LL * 1440LL * 4LL * 3LL) / 2LL);
        provider.setViewportPixels(7680, 4320);
        QCOMPARE(provider.memCacheBudget(), chitra::MapTileProvider::kMaxMemCacheBytes);

        // During a zoom-in transition, retained tiles capture only outgoing tiles visible before
        // or after the step (dropping the off-screen pan ring) and stay alive across a rapid
        // zoom reversal (5 -> 6 -> 5.6) until the replacement zoom finishes.
        chitra::MapController map(QString(), nullptr);
        map.setTileProvider(&provider);
        map.setDisplayMetrics(900.0, 600.0, 2.0);
        map.setCenterAndZoom(37.7749, -122.4194, 5.0);
        map.finishTileTransition(5);

        auto *tileModel = qobject_cast<QAbstractItemModel *>(map.tileModel());
        QVERIFY(tileModel != nullptr);
        const int totalBefore = tileModel->rowCount();
        int visibleBefore = 0;
        for (int r = 0; r < totalBefore; ++r) {
            const QModelIndex idx = tileModel->index(r, 0);
            const double sx = tileModel->data(idx, chitra::MapTileModel::ScreenXRole).toDouble();
            const double sy = tileModel->data(idx, chitra::MapTileModel::ScreenYRole).toDouble();
            const double sz = tileModel->data(idx, chitra::MapTileModel::TileSizeRole).toDouble();
            if (sx < 900.0 && sx + sz > 0.0 && sy < 600.0 && sy + sz > 0.0)
                ++visibleBefore;
        }
        QVERIFY(visibleBefore > 0);
        QVERIFY(visibleBefore < totalBefore); // pan ring exists on active layer

        const auto retainedCount = [&]() {
            int count = 0;
            for (int r = 0; r < tileModel->rowCount(); ++r) {
                const QModelIndex idx = tileModel->index(r, 0);
                if (tileModel->data(idx, chitra::MapTileModel::RetainedRole).toBool())
                    ++count;
            }
            return count;
        };

        map.setCenterAndZoom(37.7749, -122.4194, 6.0);
        QCOMPARE(retainedCount(), visibleBefore);
        QVERIFY(retainedCount() < totalBefore);

        // Rapid zoom reversal (6.0 -> 5.6, still tileZ == 6) preserves every captured fallback tile.
        map.setCenterAndZoom(37.7749, -122.4194, 5.6);
        QCOMPARE(retainedCount(), visibleBefore);

        // Completion of the replacement zoom level clears the fallback layer.
        map.finishTileTransition(6);
        QCOMPARE(retainedCount(), 0);
    }

    // Polygons are drawn in pieces and bands of rows because that is quicker. The picture has to be
    // the one that filling each feature whole gives: land, lakes, ice, towns and relief, in both styles.
    void basemapPiecesAndBandsDrawWhatWholeFillsDo() {
        chitra::Basemap bm(chitra::Basemap::findBasemapFile());
        const std::tuple<int, int, int> tiles[] = {{0, 0, 0},   {1, 1, 0},   {2, 2, 1},    {3, 4, 2},    {3, 1, 3},     {4, 8, 5},
                                                   {5, 9, 12},  {5, 17, 10}, {6, 33, 21},  {7, 66, 43},  {8, 135, 93},  {10, 301, 385}};
        for (const QString style : {"light", "dark"}) {
            for (const int px : {384, 768}) {
                QVector<QImage> fast;
                bm.setWholeFills(false);
                for (const auto &[z, x, y] : tiles)
                    fast.push_back(bm.renderTile(style, z, x, y, px));
                bm.setWholeFills(true);
                int at = 0;
                for (const auto &[z, x, y] : tiles) {
                    const QImage whole = bm.renderTile(style, z, x, y, px);
                    const QImage &pieces = fast.at(at++);
                    QCOMPARE(pieces.size(), whole.size());
                    int worst = 0, off = 0;
                    for (int row = 0; row < px; ++row) {
                        const QRgb *a = reinterpret_cast<const QRgb *>(pieces.constScanLine(row));
                        const QRgb *b = reinterpret_cast<const QRgb *>(whole.constScanLine(row));
                        for (int col = 0; col < px; ++col) {
                            const int d = std::max({std::abs(qRed(a[col]) - qRed(b[col])), std::abs(qGreen(a[col]) - qGreen(b[col])),
                                                    std::abs(qBlue(a[col]) - qBlue(b[col]))});
                            worst = std::max(worst, d);
                            off += d > 2;
                        }
                    }
                    // Where two pieces touch, the edge of each is smoothed alone: a few pixels of a
                    // coast differ by a little (26 at most, by 11 levels). A lost island, hole or
                    // band, or a cut beside a row, is hundreds of pixels.
                    QVERIFY2(worst <= 48 && off <= 80, qPrintable(QString("%1 tile %2/%3/%4 at %5 px: worst %6, %7 pixels off")
                                                         .arg(style).arg(z).arg(x).arg(y).arg(px).arg(worst).arg(off)));
                }
            }
        }
    }

    void basemapTilesShowTheSameMapAtEverySize() {
        chitra::Basemap bm(chitra::Basemap::findBasemapFile());
        const auto isWater = [](QRgb c) { return qBlue(c) - qRed(c) > 10; }; // in the light style
        const auto name = [](int z, int x, int y) { return QString("tile %1/%2/%3").arg(z).arg(x).arg(y); };
        for (const auto &[z, tx, ty] : {std::tuple{1, 1, 0}, std::tuple{2, 2, 1}, std::tuple{3, 4, 2},
                                         std::tuple{3, 1, 3}, std::tuple{5, 9, 12}, std::tuple{8, 135, 93}}) {
            const QImage small = bm.renderTile("light", z, tx, ty, 256);
            const QImage large = bm.renderTile("light", z, tx, ty, 768);
            QCOMPARE(large.size(), QSize(768, 768));
            const QImage shrunk = large.scaled(256, 256, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            int water = 0;
            QVector<int> differing(256, 0); // per row
            for (int y = 0; y < 256; ++y) {
                for (int x = 0; x < 256; ++x) {
                    water += isWater(small.pixel(x, y));
                    differing[y] += isWater(small.pixel(x, y)) != isWater(shrunk.pixel(x, y));
                }
            }
            QVERIFY2(water > 256 * 256 / 20 && water < 256 * 256 * 19 / 20, qPrintable(name(z, tx, ty)));
            // A band is 10 rows of the small tile or more. Coasts and thin lines differ here and there.
            std::sort(differing.begin(), differing.end(), std::greater<int>());
            QVERIFY2(differing.at(7) < 26, qPrintable(QString("%1: 8 rows differ in %2 or more of 256 pixels")
                                                          .arg(name(z, tx, ty)).arg(differing.at(7))));

            // A seam is a row of land unlike the rows above and below it, which are alike.
            const auto gray = [&](int x, int y) { return qGray(large.pixel(x, y)); };
            for (int row = 32; row < 768; row += 32) {
                int seam = 0;
                for (int x = 0; x < 768; ++x) {
                    const int above = gray(x, row - 2);
                    if (!isWater(large.pixel(x, row - 2)) && std::abs(above - gray(x, row + 1)) <= 1
                        && (std::abs(gray(x, row - 1) - above) > 2 || std::abs(gray(x, row) - above) > 2))
                        ++seam;
                }
                QVERIFY2(seam < 24, qPrintable(QString("%1: %2 pixels of a seam at row %3")
                                                   .arg(name(z, tx, ty)).arg(seam).arg(row)));
            }
        }

        // Places far from any coast or line, by what most of the pixels around them show.
        const auto waterAt = [&](int z, double lat, double lon) {
            const double wx = chitra::MapController::lonToWorldX(lon) * (1 << z);
            const double wy = chitra::MapController::latToWorldY(lat) * (1 << z);
            const QImage tile = bm.renderTile("light", z, int(wx), int(wy), 768);
            const int px = std::clamp(int((wx - int(wx)) * 768), 2, 765);
            const int py = std::clamp(int((wy - int(wy)) * 768), 2, 765);
            int water = 0;
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx)
                    water += isWater(tile.pixel(px + dx, py + dy));
            }
            return water > 12;
        };
        const std::pair<double, double> land[] = {{23, 10}, {23, 45}, {60, 100}, {-25, 134}, {-10, -55}, {38.5, -98.5}};
        const std::pair<double, double> sea[] = {{30, -40}, {-20, 80}, {34.5, 18.5}, {43.2, 34}, {60, -86},
                                                 {25, -90},  {40, 135}, {15, 88},     {41.5, 51}};
        for (const int z : {1, 3, 5, 8}) {
            for (const auto &[lat, lon] : land)
                QVERIFY2(!waterAt(z, lat, lon), qPrintable(QString("water at %1, %2 at zoom %3").arg(lat).arg(lon).arg(z)));
            for (const auto &[lat, lon] : sea)
                QVERIFY2(waterAt(z, lat, lon), qPrintable(QString("land at %1, %2 at zoom %3").arg(lat).arg(lon).arg(z)));
        }
    }

    void offlineBasemapRenderingAndCorruptionResilience() {
        const QString basemapPath = chitra::Basemap::findBasemapFile();
        QVERIFY2(!basemapPath.isEmpty() && QFileInfo::exists(basemapPath),
                 "Bundled share/basemap/world.cbm must be discoverable");

        chitra::Basemap bm(basemapPath);
        QVERIFY(!bm.isValid()); // Lazy: not loaded until first render

        auto hasColorNear = [](const QImage &img, const QColor &target, int tol = 10) {
            for (int y = 0; y < img.height(); y += 2) {
                for (int x = 0; x < img.width(); x += 2) {
                    const QColor c = img.pixelColor(x, y);
                    if (std::abs(c.red() - target.red()) <= tol
                        && std::abs(c.green() - target.green()) <= tol
                        && std::abs(c.blue() - target.blue()) <= tol) {
                        return true;
                    }
                }
            }
            return false;
        };

        // 1. Dark and light ocean tile (South Pacific: z=4, x=1, y=10) renders bathymetry ocean
        const QImage darkOcean = bm.renderTile("dark", 4, 1, 10, 256);
        const QImage lightOcean = bm.renderTile("light", 4, 1, 10, 256);
        QVERIFY(bm.isValid());
        QCOMPARE(darkOcean.size(), QSize(256, 256));
        QCOMPARE(lightOcean.size(), QSize(256, 256));
        QVERIFY(darkOcean.pixelColor(128, 128).blue() > darkOcean.pixelColor(128, 128).red());
        QVERIFY(darkOcean.pixelColor(128, 128).lightness() < 55);
        QVERIFY(lightOcean.pixelColor(128, 128).blue() > lightOcean.pixelColor(128, 128).red());
        QVERIFY(lightOcean.pixelColor(128, 128).lightness() > 175);

        // 1b. Standalone embedded resource fallback: works even when the binary is copied
        //     into an isolated directory with no external share/ directory nearby.
        QCOMPARE(chitra::Basemap::findBasemapFile(QStringLiteral("/nonexistent/bin")),
                 QStringLiteral(":/basemap/world.cbm"));
        const QResource embeddedRes(QStringLiteral(":/basemap/world.cbm"));
        QVERIFY(embeddedRes.isValid());
        QCOMPARE(embeddedRes.compressionAlgorithm(), QResource::NoCompression);
        chitra::Basemap embeddedBm(QStringLiteral(":/basemap/world.cbm"));
        const QImage embeddedSf = embeddedBm.renderTile("dark", 6, 10, 24, 256);
        QVERIFY(!embeddedSf.isNull());
        QVERIFY(hasColorNear(embeddedSf, QColor("#132030"), 14));
        QVERIFY(hasColorNear(embeddedSf, QColor("#232A32"), 12));

        // 2. San Francisco Bay Area coastal tile at z=6 (x=10, y=24) has BOTH ocean & land
        //    plus bathymetry/relief/border detail in both dark and light themes.
        const QImage sfDark = bm.renderTile("dark", 6, 10, 24, 512);
        const QImage sfLight = bm.renderTile("light", 6, 10, 24, 512);
        QVERIFY(!sfDark.isNull());
        QVERIFY(!sfLight.isNull());
        QVERIFY(hasColorNear(sfDark, QColor("#132030"), 14));  // dark ocean
        QVERIFY(hasColorNear(sfDark, QColor("#232A32"), 12));  // dark land
        QVERIFY(hasColorNear(sfLight, QColor("#D4E3F0"), 16)); // light ocean
        QVERIFY(hasColorNear(sfLight, QColor("#F2F0EB"), 12)); // light land
        QVERIFY(sfDark != sfLight);

        // 3. Overzoomed city-level tile (San Francisco z=10, x=163, y=395) still renders land + water
        const QImage sfZ10 = bm.renderTile("dark", 10, 163, 395, 512);
        QVERIFY(!sfZ10.isNull());
        QVERIFY(hasColorNear(sfZ10, QColor("#132030"), 14));
        QVERIFY(hasColorNear(sfZ10, QColor("#232A32"), 12));

        // 3b. Screen-space labels include marine oceans + GeoNames towns, offline reverse geocoding
        //     and offline place search return accurate results.
        const auto worldLabels = bm.visibleLabels(0.5, 0.45, 2.0, 1280, 800);
        bool sawCountry = false;
        bool sawMarine = false;
        for (const auto &l : worldLabels) {
            if (l.kind == chitra::Basemap::LabelCountry)
                sawCountry = true;
            if (l.kind == chitra::Basemap::LabelMarine)
                sawMarine = true;
        }
        QVERIFY(sawCountry);
        QVERIFY(sawMarine);
        QCOMPARE(bm.nearestPlaceName(37.7749, -122.4194), QString("San Francisco"));
        // Far north, where the map is stretched most, and across the date line.
        QCOMPARE(bm.nearestPlaceName(70.44, 18.9553), QString("Hansnes"));
        QCOMPARE(bm.nearestPlaceName(70.50, 18.9553), QString("Hansnes"));
        QCOMPARE(bm.nearestPlaceName(78.97, 15.6267), QString("Longyearbyen"));
        QCOMPARE(bm.nearestPlaceName(82.5, -62.3), QString("Alert"));
        QCOMPARE(bm.nearestPlaceName(-77.85, 166.67), QString("Scott Base"));
        QCOMPARE(bm.nearestPlaceName(74.0, -40.0), QString("Greenland"));
        QCOMPARE(bm.nearestPlaceName(64.5, -114.4), QString());
        QCOMPARE(bm.nearestPlaceName(-16.5, -179.9), QString("Labasa"));
        QCOMPARE(bm.nearestPlaceName(-0.2, -78.5), QString("Quito"));
        const QVariantList tokyoHits = bm.searchPlaces(QStringLiteral("Tokyo"), 5);
        QVERIFY(!tokyoHits.isEmpty());
        QCOMPARE(tokyoHits.first().toMap().value("name").toString(), QString("Tokyo"));
        // Verify GeoNames cities15000 town lookup works (e.g. Palo Alto)
        const QVariantList paHits = bm.searchPlaces(QStringLiteral("Palo Alto"), 5);
        QVERIFY(!paHits.isEmpty());
        QCOMPARE(paHits.first().toMap().value("name").toString(), QString("Palo Alto"));

        // 4. Unload releases memory and transparently reloads on next render
        bm.unload();
        QVERIFY(!bm.isValid());
        const QImage sfDarkReloaded = bm.renderTile("dark", 6, 10, 24, 512);
        QVERIFY(bm.isValid());
        QCOMPARE(sfDarkReloaded, sfDark);

        // Zoomed-out tiles are coastline-heavy. A coast pen wider than 1 device px sends
        // them down Qt's general stroker and makes them pop in one by one. Compare against
        // 256 px (always a hairline) so the bound holds on any machine: 384 px costs
        // about 1.5x as much when healthy and over 6x when broken.
        auto renderWorldMs = [&bm](int px) {
            QElapsedTimer timer;
            timer.start();
            for (int y = 0; y < 2; ++y) {
                for (int x = 0; x < 2; ++x)
                    bm.renderTile("dark", 1, x, y, px);
            }
            return timer.nsecsElapsed() / 1e6;
        };
        renderWorldMs(256); // warm the decoded source tiles
        // Fastest of a few interleaved runs: other load only ever adds time, and a burst
        // during one sample must not decide the ratio. Every run counts; none is retried.
        double smallMs = std::numeric_limits<double>::max();
        double largeMs = std::numeric_limits<double>::max();
        for (int run = 0; run < 3; ++run) {
            smallMs = std::min(smallMs, renderWorldMs(256));
            largeMs = std::min(largeMs, renderWorldMs(384));
        }
        QVERIFY2(largeMs < smallMs * 3.5,
                 qPrintable(QStringLiteral("world tiles: %1 ms at 256 px, %2 ms at 384 px")
                                .arg(smallMs).arg(largeMs)));

        // 5. Missing and corrupt basemap files fail gracefully without crashing
        QTemporaryDir dir;
        chitra::Basemap missing(dir.filePath("does-not-exist.cbm"));
        QVERIFY(!missing.ensureLoaded());
        QVERIFY(missing.renderTile("dark", 2, 1, 1, 256).isNull());

        const QString badMagicPath = dir.filePath("bad-magic.cbm");
        {
            QFile f(badMagicPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("NOPE12345678901234567890");
        }
        chitra::Basemap badMagic(badMagicPath);
        QVERIFY(!badMagic.ensureLoaded());
        QVERIFY(badMagic.renderTile("dark", 2, 1, 1, 256).isNull());

        // Truncated valid file must also be rejected cleanly
        const QString truncPath = dir.filePath("truncated.cbm");
        {
            QFile src(basemapPath);
            QVERIFY(src.open(QIODevice::ReadOnly));
            QFile dst(truncPath);
            QVERIFY(dst.open(QIODevice::WriteOnly));
            dst.write(src.read(128));
        }
        chitra::Basemap truncated(truncPath);
        QVERIFY(!truncated.ensureLoaded());
        QVERIFY(truncated.renderTile("dark", 2, 1, 1, 256).isNull());

        // MapTileProvider with missing basemap completes with transparent fallback tile (no hang/crash)
        chitra::MapTileProvider missingProv(dir.filePath("nope.cbm"));
        std::unique_ptr<QQuickImageResponse> fallbackResp(missingProv.requestImageResponse("dark/2/1/1", QSize(256, 256)));
        QSignalSpy fallbackDone(fallbackResp.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(fallbackDone.count(), 1);
        std::unique_ptr<QQuickTextureFactory> fallbackTex(fallbackResp->textureFactory());
        QVERIFY(fallbackTex != nullptr);
        QCOMPARE(fallbackTex->image().pixelColor(0, 0).alpha(), 0);
    }

    // Photos in a small town are named after it, not after the larger town down the road; the
    // outer districts of a city stay the city's.
    void smallTownsNameTheirPhotos() {
        chitra::Basemap bm;
        struct Spot {
            double lat, lon;
            const char *name;
        };
        for (const Spot &spot : {Spot{34.5958, -120.1376, "Solvang"}, Spot{34.6678, -120.1149, "Los Olivos"},
                                 Spot{37.4636, -122.4286, "Half Moon Bay"}, Spot{37.859, -122.485, "Sausalito"},
                                 Spot{36.555, -121.923, "Carmel-by-the-Sea"}, Spot{37.189, -112.998, "Springdale"},
                                 Spot{37.753, -122.495, "San Francisco"}, Spot{37.76, -122.415, "San Francisco"},
                                 Spot{48.887, 2.343, "Paris"}})
            QCOMPARE(bm.nearestTownName(spot.lat, spot.lon), QString(spot.name));
        // A letter that is two in lower case.
        QCOMPARE(bm.searchPlaces(QString::fromUtf8("\u0130zmir")).value(0).toMap().value("name").toString(),
                 QString::fromUtf8("\u0130zmir"));
        // A town that is picked in the map's search field is shown where its name is drawn.
        for (const char *name : {"Solvang", "Sausalito", "Hansnes"}) {
            const QVariantMap town = bm.searchPlaces(name).value(0).toMap();
            QCOMPARE(town.value("name").toString(), QString(name));
            QStringList drawn;
            for (const auto &label : bm.visibleLabels((town.value("lon").toDouble() + 180) / 360,
                                                      0.5 - std::atanh(std::sin(qDegreesToRadians(town.value("lat").toDouble()))) / (2 * M_PI),
                                                      town.value("zoom").toDouble(), 800, 600))
                drawn << label.name;
            QVERIFY2(drawn.contains(name), name);
        }
        const QVariantList hits = bm.searchPlaces("SOLVANG");
        QCOMPARE(hits.value(0).toMap().value("name").toString(), QString("Solvang"));
        QCOMPARE(bm.searchPlaces(QString::fromUtf8("S\u00c3O PAU")).value(0).toMap().value("name").toString(),
                 QString::fromUtf8("S\u00e3o Paulo"));
    }

    // Naming looks in widening circles and stops early. The answer is the one a look at every
    // label of the file gives.
    void nearestTownIsTheBestOfAll() {
        struct City {
            double lat, lon, reachKm;
            QString name;
        };
        const QByteArray raw = basemapLabels(bundledBasemap());
        QVector<City> cities;
        for (qsizetype at = 8; at < raw.size(); at += 14 + uchar(raw.at(at + 13))) {
            if (raw.at(at) != chitra::Basemap::LabelCity)
                continue;
            const double x = qFromLittleEndian<quint32>(raw.cbegin() + at + 4) / 4294967296.0;
            const double y = qFromLittleEndian<quint32>(raw.cbegin() + at + 8) / 4294967296.0;
            cities.append({qRadiansToDegrees(std::atan(std::sinh(M_PI * (1 - 2 * y)))), x * 360 - 180,
                           uchar(raw.at(at + 12)) / 10.0, QString::fromUtf8(raw.mid(at + 14, uchar(raw.at(at + 13))))});
        }
        QVERIFY(cities.size() > 200000);

        // Spots around towns, so on land, with more of them far north and by the antimeridian.
        std::mt19937 random(7);
        const auto pick = [&](const std::function<bool(const City &)> &wanted, int count, QVector<std::pair<double, double>> *spots) {
            QVector<const City *> among;
            for (const City &city : std::as_const(cities)) {
                if (wanted(city))
                    among.append(&city);
            }
            QVERIFY(!among.isEmpty());
            std::uniform_int_distribution<int> which(0, int(among.size()) - 1);
            std::uniform_real_distribution<double> off(-0.8, 0.8);
            for (int i = 0; i < count; ++i) {
                const City &city = *among.at(which(random));
                double lon = city.lon + off(random) * (i % 3 ? 0.3 : 1.5);
                lon -= 360 * std::floor((lon + 180) / 360);
                spots->append({city.lat + off(random) * (i % 3 ? 0.3 : 1.0), lon});
            }
        };
        QVector<std::pair<double, double>> spots{{-16.5, -179.9}, {-16.5, 179.9}, {82.5, -62.3}, {85.0, 20.0},
                                                 {89.0, 0.0}, {-77.85, 166.67}, {64.5, -114.4}};
        pick([](const City &) { return true; }, 250, &spots);
        pick([](const City &c) { return c.lat > 60; }, 80, &spots);
        pick([](const City &c) { return std::abs(c.lon) > 177; }, 40, &spots);
        QVERIFY(!QTest::currentTestFailed());

        chitra::Basemap bm;
        for (const double maxKm : {90.0, 12.0, 300.0}) {
            for (const auto &[lat, lon] : std::as_const(spots)) {
                QString best;
                double bestScore = std::numeric_limits<double>::max();
                for (const City &city : std::as_const(cities)) {
                    if (std::abs(city.lat - lat) > maxKm / 110) // farther than maxKm, whatever the longitude
                        continue;
                    const double km = chitra::haversineKm(lat, lon, city.lat, city.lon);
                    if (km <= maxKm && km - city.reachKm < bestScore) {
                        bestScore = km - city.reachKm;
                        best = city.name;
                    }
                }
                QVERIFY2(bm.nearestTownName(lat, lon, maxKm) == best,
                         qPrintable(QStringLiteral("at %1, %2 within %3 km: %4, not %5")
                                        .arg(lat).arg(lon).arg(maxKm)
                                        .arg(bm.nearestTownName(lat, lon, maxKm), best)));
            }
        }
    }

    // A map of a few labels, where distances are exact.
    void namesAndDrawsMadeLabels() {
        using chitra::Basemap;
        const auto record = [](quint8 kind, quint8 sizeClass, quint16 zoomMask, double lat, double lon,
                               quint8 reach, const QByteArray &name) {
            const double y = 0.5 - std::atanh(std::sin(qDegreesToRadians(lat))) / (2 * M_PI);
            QByteArray out(14, 0);
            out[0] = char(kind);
            out[1] = char(sizeClass);
            qToLittleEndian<quint16>(zoomMask, out.data() + 2);
            qToLittleEndian<quint32>(quint32((lon + 180) / 360 * 4294967296.0), out.data() + 4);
            qToLittleEndian<quint32>(quint32(y * 4294967296.0), out.data() + 8);
            out[12] = char(reach);
            out[13] = char(name.size());
            return out + name;
        };
        // Sorted by longitude within each group. A degree of latitude is 111.19 km.
        const QByteArrayList main{record(Basemap::LabelState, 0, 0xffff, 10 + 200 / 111.19, -100, 0, "Region"),
                                  record(Basemap::LabelCity, 1, 0xffff, 70, 10, 100, "Wide"),
                                  record(Basemap::LabelCity, 3, 0xffff, 40, 50, 0, "Lone")};
        const QByteArrayList towns{record(Basemap::LabelCity, 4, 0xfe00, 70 + 15 / 111.19, 10, 0, "Hamlet"),
                                   record(Basemap::LabelCity, 4, 0, 40.5, 50, 5, "Twin"),
                                   record(Basemap::LabelCity, 4, 0, 30, 60, 30, "Twin")};
        QByteArray labels(8, 0);
        qToLittleEndian<quint32>(quint32(main.size()), labels.data());
        qToLittleEndian<quint32>(quint32(towns.size()), labels.data() + 4);
        labels += main.join() + towns.join();

        QTemporaryDir dir;
        const QString path = dir.filePath("made.cbm");
        QVERIFY(write(path, withLabels(bundledBasemap(), labels)));
        Basemap bm(path);
        QVERIFY(bm.ensureLoaded());

        // 6 km from the hamlet and 9 from the city, which reaches 10 km from its point.
        QCOMPARE(bm.nearestTownName(70 + 9 / 111.19, 10), QString("Wide"));
        QCOMPARE(bm.nearestTownName(70 + 14 / 111.19, 10), QString("Hamlet"));
        // Where the map is stretched or not: within 90 km, and a region three times as far.
        QCOMPARE(bm.nearestPlaceName(40 - 88 / 111.19, 50), QString("Lone"));
        QCOMPARE(bm.nearestPlaceName(40 - 95 / 111.19, 50), QString());
        QCOMPARE(bm.nearestPlaceName(70 - 88 / 111.19, 10), QString("Wide"));
        QCOMPARE(bm.nearestPlaceName(70 - 95 / 111.19, 10), QString());
        QCOMPARE(bm.nearestPlaceName(10, -100), QString("Region"));
        QCOMPARE(bm.nearestTownName(10, -100), QString());

        const auto drawn = [&](double zoom, double lat, double lon) {
            QStringList names;
            const double y = 0.5 - std::atanh(std::sin(qDegreesToRadians(lat))) / (2 * M_PI);
            for (const auto &label : bm.visibleLabels((lon + 180) / 360, y, zoom, 800, 600))
                names << label.name;
            return names;
        };
        QCOMPARE(drawn(8.4, 70, 10), QStringList{"Wide"});
        QCOMPARE(drawn(9, 70, 10), (QStringList{"Wide", "Hamlet"}));
        QCOMPARE(drawn(12, 30, 60), QStringList()); // known by name, never drawn

        QCOMPARE(bm.findPlace("Hamlet", chitra::PlaceMatch::Whole), QVariantMap());
        QCOMPARE(bm.findTown("hamlet").value("name").toString(), QString("Hamlet"));
        QCOMPARE(bm.findTown("Ham"), QVariantMap());
        QCOMPARE(bm.findTown("Lone"), QVariantMap());
        QVERIFY(std::abs(bm.findTown("Twin").value("lat").toDouble() - 30) < 0.001); // the wider one
        const QVariantList twins = bm.searchPlaces("twin");
        QCOMPARE(twins.size(), 2);
        QVERIFY(std::abs(twins.at(0).toMap().value("lat").toDouble() - 30) < 0.001);
    }

    void damagedBasemapLabels() {
        const QByteArray file = bundledBasemap();
        const QByteArray raw = basemapLabels(file);
        QTemporaryDir dir;
        const auto loads = [&](const QByteArray &labels) {
            const QString path = dir.filePath("damaged.cbm");
            if (!write(path, withLabels(file, labels)))
                return true;
            chitra::Basemap damaged(path);
            const bool loaded = damaged.ensureLoaded();
            const bool named = !damaged.nearestPlaceName(48.8584, 2.2945).isEmpty()
                || !damaged.searchPlaces("Paris").isEmpty() || !damaged.visibleLabels(0.5, 0.4, 10, 800, 600).isEmpty();
            return loaded || named;
        };
        QVERIFY(loads(raw));
        QVERIFY(!loads("not a table of labels"));
        for (const qsizetype size : {qsizetype(1), qsizetype(7), qsizetype(8), qsizetype(20), raw.size() / 2, raw.size() - 1})
            QVERIFY2(!loads(raw.left(size)), qPrintable(QString::number(size)));
        QVERIFY(!loads(raw + '\0'));

        const quint32 mainCount = qFromLittleEndian<quint32>(raw.cbegin());
        const quint32 townCount = qFromLittleEndian<quint32>(raw.cbegin() + 4);
        const auto patched = [&](qsizetype at, quint32 value) {
            QByteArray out = raw;
            qToLittleEndian<quint32>(value, out.data() + at);
            return out;
        };
        QVERIFY(!loads(patched(0, mainCount + 1)));
        QVERIFY(!loads(patched(4, townCount - 1)));
        QVERIFY(!loads(patched(4, 0xffffffffU)));
        qsizetype firstTown = 8;
        for (quint32 i = 0; i < mainCount; ++i)
            firstTown += 14 + uchar(raw.at(firstTown + 13));
        QVERIFY(!loads(patched(8 + 4, 0xffffffffU)));         // main out of order
        QVERIFY(!loads(patched(firstTown + 4, 0xffffffffU))); // towns out of order
        QByteArray wrong = raw;
        wrong[firstTown] = char(chitra::Basemap::LabelState); // a town that is no city
        QVERIFY(!loads(wrong));
        wrong = raw;
        wrong[firstTown + 12] = char(121); // reaches farther than naming looks
        QVERIFY(!loads(wrong));
    }

    void thumbWatchersTellOnlyTheTileShowingThePhoto() {
        chitra::ThumbWatchers watchers;
        ThumbTile one, two;
        auto gone = std::make_unique<ThumbTile>();
        watchers.watch(&one, "a");
        watchers.watch(&two, "b");
        watchers.watch(gone.get(), "a");
        watchers.arrived("a");
        QCOMPARE(QList<int>({one.arrivals, two.arrivals, gone->arrivals}), QList<int>({1, 0, 1}));
        gone.reset();
        watchers.watch(&one, "b"); // reused for another photo
        watchers.arrived("a");
        QCOMPARE(QList<int>({one.arrivals, two.arrivals}), QList<int>({1, 0}));
        watchers.arrived("b");
        QCOMPARE(QList<int>({one.arrivals, two.arrivals}), QList<int>({2, 1}));
        watchers.watch(&two, QString());
        watchers.arrived("b");
        watchers.arrived(QString());
        QCOMPARE(QList<int>({one.arrivals, two.arrivals}), QList<int>({3, 1}));

        // Shared grace timer (#375): fires for armed items, skips cancelled and destroyed items.
        ThumbTile due, cancelled;
        auto deleted = std::make_unique<ThumbTile>();
        watchers.armGrace(&due, 25);
        watchers.armGrace(&cancelled, 25);
        watchers.armGrace(deleted.get(), 25);
        watchers.cancelGrace(&cancelled);
        deleted.reset();
        QTRY_COMPARE(due.graceExpired, 1);
        QTest::qWait(50);
        QCOMPARE(due.graceExpired, 1);
        QCOMPARE(cancelled.graceExpired, 0);
    }

    // Places asks for its pins' thumbnails once for each set of pins, not on every move of the map.
    // An ask made before iCloud is connected is dropped, so it is made again once it is, and again
    // after a sync that left the photos as they were: a download may have failed meanwhile.
    void mapPinsAskForThumbnailsAgainOnceICloudConnects() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "pin";
            a.filename = "pin.jpg";
            a.captureEpochMs = 1700000000000LL;
            a.localDay = 20231114;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a}));
            QVERIFY(db.setAssetLocation("icloud", "pin", 37.7749, -122.4194));
        }
        const QString logPath = dir.filePath("requests.jsonl");
        opts.syncExecutable = dir.filePath("mock-sync");
        QVERIFY(write(opts.syncExecutable, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "log = Path(args[args.index('--db') + 1]).parent.parent / 'requests.jsonl'\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    if msg.get('cmd') == 'auth_resume':\n"
            "        print(json.dumps({'event':'auth_state','state':'needs_login'}), flush=True)\n"
            "    elif msg.get('cmd') == 'fetch_assets':\n"
            "        with log.open('a') as f: f.write(json.dumps(msg) + '\\n')\n"
            "    elif msg.get('cmd') == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(opts.syncExecutable, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.syncExecutable = standIn(opts.syncExecutable);
        opts.autoStartICloud = true;
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.authState(), QString("needs_login"));
        const auto asked = [&] {
            QStringList ids;
            for (const QByteArray &line : readFile(logPath).split('\n')) {
                const QJsonObject msg = QJsonDocument::fromJson(line).object();
                if (msg.value("tier").toString() != "thumb") // previews are prepared meanwhile
                    continue;
                for (const auto &id : msg.value("asset_ids").toArray())
                    ids << id.toString();
            }
            return ids;
        };

        std::unique_ptr<chitra::MapTileProvider> tiles(backend.createMapTileProvider());
        auto detach = qScopeGuard([&backend] { backend.detachMapTileProvider(); });
        auto *map = backend.mapController();
        QSignalSpy needed(map, &chitra::MapController::mapThumbnailsNeeded);
        map->setDisplayMetrics(900, 600, 1);
        backend.setView("map");
        QTRY_COMPARE(mapPins(*map).size(), 1);
        QTRY_VERIFY(needed.count() >= 1);
        const int before = needed.count();
        for (int i = 0; i < 5; ++i)
            map->panByPixels(3, 2);
        QCOMPARE(needed.count(), before); // the same pin: not asked for on every move

        emit backend.icloudSource()->authRequired("authenticated", {});
        QTRY_COMPARE(asked(), QStringList({"pin"}));

        emit backend.icloudSource()->syncProgress("icloud", 0, 0, "changes");
        emit backend.icloudSource()->syncProgress("icloud", 0, 0, "idle");
        QTRY_COMPARE(asked(), QStringList({"pin", "pin"}));
    }

    // A lookup of missing thumbnails still under way when it is no longer wanted asks the sidecar
    // for nothing: the map moved on, the album list was replaced, or the session ended.
    void outdatedThumbnailLookupsAskForNothing() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (const QString id : {"cover", "cover2", "a", "b1", "b2", "c", "drawer", "signedout", "mark1", "mark2", "mark3"}) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = id;
                a.filename = id + ".jpg";
                a.captureEpochMs = 1700000000000LL - assets.size();
                a.localDay = 20231114;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            QVERIFY(db.upsertAlbum({"icloud", "album", "", "album", "Before", "", 0, true, "cover", 1}));
        }
        const QString logPath = dir.filePath("requests.jsonl");
        opts.syncExecutable = dir.filePath("mock-sync");
        QVERIFY(write(opts.syncExecutable, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "log = Path(args[args.index('--db') + 1]).parent.parent / 'requests.jsonl'\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    if msg.get('cmd') == 'auth_resume':\n"
            "        print(json.dumps({'event':'auth_state','state':'needs_login'}), flush=True)\n"
            "    elif msg.get('cmd') == 'fetch_assets':\n"
            "        with log.open('a') as f: f.write(json.dumps(msg) + '\\n')\n"
            "    elif msg.get('cmd') == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(opts.syncExecutable, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.syncExecutable = standIn(opts.syncExecutable);
        opts.autoStartICloud = true;
        QThreadPool *pool = nullptr;
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.authState(), QString("needs_login"));
        QTRY_COMPARE(backend.userAlbums().size(), 1);
        const auto asked = [&] {
            QStringList ids;
            for (const QByteArray &line : readFile(logPath).split('\n')) {
                const QJsonObject msg = QJsonDocument::fromJson(line).object();
                if (msg.value("tier").toString() != "thumb") // previews are prepared meanwhile
                    continue;
                for (const auto &id : msg.value("asset_ids").toArray())
                    ids << id.toString();
            }
            return ids;
        };
        const auto session = [&](const QString &state) { emit backend.icloudSource()->authRequired(state, {}); };

        // The album list is replaced while its covers wait for a thread: only the new list's
        // cover is asked for.
        QVERIFY(pool->waitForDone(10000));
        QSemaphore busy;
        for (int i = 0; i < 2; ++i)
            pool->start([&busy] { busy.acquire(); });
        auto freePool = qScopeGuard([&] { busy.release(2); });
        session("authenticated");
        QVERIFY(execSql(dbPath, "UPDATE albums SET title = 'After', cover_asset_id = 'cover2';"));
        emit backend.icloudSource()->syncProgress("icloud", 0, 0, "indexing");
        emit backend.icloudSource()->catalogChanged(false);
        emit backend.icloudSource()->syncProgress("icloud", 0, 0, "idle");
        QTRY_COMPARE(backend.userAlbums().first().toMap().value("title").toString(), QString("After"));
        freePool.dismiss();
        busy.release(2);
        QVERIFY(pool->waitForDone(10000));
        backend.requestMapThumbnails({"icloud|mark1"}); // asked for after what the covers' lookup posted
        QTRY_COMPARE(asked(), QStringList({"cover2", "mark1"}));

        // The map moves twice while its first lookup is held at its first read.
        struct Held {
            std::atomic<int> reads{0};
            QSemaphore started, go;
        } held;
        sqlite3 *shared = backend.database()->handle();
        sqlite3_trace_v2(shared, SQLITE_TRACE_STMT, [](unsigned, void *ctx, void *stmt, void *) {
            auto *h = static_cast<Held *>(ctx);
            if (strstr(sqlite3_sql(static_cast<sqlite3_stmt *>(stmt)), "a.asset_id = ?2") && ++h->reads == 1) {
                h->started.release();
                h->go.tryAcquire(1, 10000);
            }
            return 0;
        }, &held);
        backend.requestMapThumbnails({"icloud|a"});
        QVERIFY(held.started.tryAcquire(1, 10000));
        backend.requestMapThumbnails({"icloud|b1", "icloud|b2"});
        backend.requestMapThumbnails({"icloud|drawer"}, true); // beside the markers: takes nothing's place
        backend.requestMapThumbnails({"icloud|c"});
        held.go.release();
        QTRY_COMPARE(asked(), QStringList({"cover2", "mark1", "drawer", "c"}));
        QCOMPARE(held.reads.load(), 3); // a, drawer and c: b1 and b2 weren't even looked up

        // Signed out after the lookup, before its answer reaches this thread. That thread takes
        // one lookup at a time, so the answer is posted once the next one reads.
        backend.requestMapThumbnails({"icloud|signedout"}, true);
        backend.requestMapThumbnails({"icloud|mark3"});
        for (int i = 0; i < 1000 && held.reads.load() < 5; ++i)
            QThread::msleep(10); // without running this thread's events
        QCOMPARE(held.reads.load(), 5);
        session("needs_login");
        QCoreApplication::processEvents();
        session("authenticated");
        backend.requestMapThumbnails({"icloud|mark2"});
        QTRY_VERIFY(asked().contains("mark2"));
        QStringList map = asked();
        map.removeAll("cover2"); // signing in again looks the cover up again, on the other pool
        QCOMPARE(map, QStringList({"mark1", "drawer", "c", "mark2"}));
        sqlite3_trace_v2(shared, 0, nullptr, nullptr);
    }

    // #10: a zoomed region decodes exactly the displayed pixels, for every EXIF orientation.
    void regionDecoderMatchesOrientedJpegPixels() {
        QTemporaryDir dir;
        const QImage pattern = zoomPattern(160, 96);
        const QRect rect(24, 16, 64, 40);
        QByteArray plainJpeg;
        {
            QBuffer buf(&plainJpeg);
            QVERIFY(buf.open(QIODevice::WriteOnly));
            QVERIFY(pattern.save(&buf, "JPEG", 100));
        }
        QSet<int> seen;
        for (int exif = 1; exif <= 8; ++exif) {
            const QString path = dir.filePath(QStringLiteral("o%1.jpg").arg(exif));
            QVERIFY(write(path, jpegWithExifOrientation(plainJpeg, exif)));
            QImageReader probe(path);
            const int transform = int(probe.transformation());
            if (exif != 1 && transform == int(QImageIOHandler::TransformationNone))
                continue;
            seen.insert(transform);
            QImageReader full(path);
            full.setAutoTransform(true);
            const QImage oracle = full.read().convertToFormat(QImage::Format_RGB32);
            QVERIFY2(!oracle.isNull(), qPrintable(path));
            QCOMPARE(chitra::region::orientedSize(path), oracle.size());

            const QRect r = rect.intersected(oracle.rect());
            const QImage region = chitra::region::decodeRegion(path, r, r.size());
            QVERIFY2(!region.isNull(), qPrintable(path));
            QCOMPARE(region.size(), r.size());
            QVERIFY2(meanAbsDiff(region, oracle.copy(r)) < 3.0, qPrintable(QStringLiteral("orientation %1").arg(exif)));

            // Scaled down to fit the requested output (the screen), same picture.
            const QSize half(r.width() / 2, r.height() / 2);
            const QImage small = chitra::region::decodeRegion(path, r, half);
            QCOMPARE(small.size(), chitra::region::regionOutputSize(r.size(), half));
            const QImage expected = oracle.copy(r).scaled(small.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            QVERIFY2(meanAbsDiff(small, expected) < 8.0, qPrintable(QStringLiteral("scaled orientation %1").arg(exif)));
        }
        QVERIFY2(seen.size() >= 2, "JPEG reader must honor the injected EXIF orientation");

        // Never upscaled past the source pixels; rects are clipped to the image.
        const QString plain = dir.filePath("o1.jpg");
        QCOMPARE(chitra::region::decodeRegion(plain, QRect(150, 90, 40, 40), QSize(400, 400)).size(), QSize(10, 6));
        QVERIFY(chitra::region::decodeRegion(plain, QRect(500, 500, 10, 10), QSize(10, 10)).isNull());
        QVERIFY(chitra::region::decodeRegion(dir.filePath("missing.jpg"), rect, rect.size()).isNull());
        QVERIFY(!chitra::region::orientedSize(dir.filePath("missing.jpg")).isValid());
        QVERIFY(chitra::region::decodeRegion(plain, rect, rect.size(), [] { return true; }).isNull());
        // JPEGs never load libheif and its codecs (~6 MB RSS). Runs before the HEIF test.
        QVERIFY(!chitra::region::heifLoadAttempted());
    }

    // #10: formats that can only decode whole refuse huge images instead of spiking RAM.
    void regionDecoderRefusesHugeWholeImageDecodes() {
        QTemporaryDir dir;
        // A PPM header claiming 6000x5000 (30 MP). Qt reports the size without pixel data;
        // a truncated PNG does not.
        const QString path = dir.filePath("huge.ppm");
        QVERIFY(write(path, QByteArray("P6\n6000 5000\n255\n")));
        QCOMPARE(chitra::region::orientedSize(path), QSize(6000, 5000));
        QVERIFY(qint64(6000) * 5000 > chitra::region::kMaxWholeDecodePixels);
        QVERIFY(chitra::region::decodeRegion(path, QRect(0, 0, 100, 100), QSize(100, 100)).isNull());
    }

    // #10: HEIC grids decode only the overlapping tiles, in displayed orientation.
    void regionDecoderReadsHeifGridTiles() {
#ifndef CHITRA_HAVE_LIBHEIF
        QSKIP("built without libheif");
#else
        QVERIFY(chitra::region::hasTiledHeif());
        heif_encoder *encoder = nullptr;
        heif_context *probe = heif_context_alloc();
        const bool canEncode = heif_context_get_encoder_for_format(probe, heif_compression_HEVC, &encoder).code == heif_error_Ok;
        if (encoder)
            heif_encoder_release(encoder);
        heif_context_free(probe);
        if (!canEncode)
            QSKIP("no HEVC encoder to build the fixture");

        QTemporaryDir dir;
        // 2x2 grid of 64 px tiles: red, green / blue, white.
        const QList<QColor> colors{Qt::red, Qt::green, Qt::blue, Qt::white};
        for (const auto &[orientation, name] : {std::pair{heif_orientation_normal, "n"}, std::pair{heif_orientation_rotate_90_cw, "r"}}) {
            const QString path = dir.filePath(QStringLiteral("grid-%1.heic").arg(name));
            QVERIFY(writeHeifGrid(path, colors, 64, orientation));

            const QSize size = chitra::region::orientedSize(path);
            QCOMPARE(size, QSize(128, 128));
            // Oracle: the whole image through the system HEIF plugin.
            QImageReader full(path);
            full.setAutoTransform(true);
            const QImage oracle = full.read().convertToFormat(QImage::Format_RGB32);
            if (oracle.isNull())
                QSKIP("no Qt HEIF image plugin for the oracle");
            QCOMPARE(oracle.size(), size);

            const QRect r(32, 32, 64, 64); // straddles all four tiles
            const QImage region = chitra::region::decodeRegion(path, r, r.size());
            QVERIFY(!region.isNull());
            QCOMPARE(region.size(), r.size());
            QVERIFY2(meanAbsDiff(region, oracle.copy(r)) < 6.0, name);
            const QImage small = chitra::region::decodeRegion(path, r, QSize(32, 32));
            QCOMPARE(small.size(), QSize(32, 32));
            QVERIFY2(meanAbsDiff(small, oracle.copy(r).scaled(32, 32, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)) < 8.0, name);

            // Pans reuse decoded tiles: the same region again comes from the tile cache and
            // matches, and releasing the cache frees them.
            QVERIFY(chitra::region::cachedTileBytes() > 0);
            const qint64 cached = chitra::region::cachedTileBytes();
            QCOMPARE(chitra::region::decodeRegion(path, r, r.size()), region);
            QCOMPARE(chitra::region::cachedTileBytes(), cached);
            chitra::region::releaseCaches();
            QCOMPARE(chitra::region::cachedTileBytes(), qint64(0));
            QCOMPARE(chitra::region::decodeRegion(path, r, r.size()), region);
        }
        // Rotated 90 CW, the top-left quadrant is the stored bottom-left tile (blue).
        const QImage rotated = chitra::region::decodeRegion(dir.filePath("grid-r.heic"), QRect(8, 8, 16, 16), QSize(16, 16));
        const QColor tl = rotated.pixelColor(8, 8);
        QVERIFY2(tl.blue() > 200 && tl.red() < 60 && tl.green() < 60, qPrintable(tl.name()));

        // A camera's grid is rarely a whole number of tiles: the padding of the right and
        // bottom tiles lands on the left or top once rotated or mirrored, and every tile then
        // starts that far further up-left. iPhone portraits are mostly rotated, so a region
        // decoded at the wrong shift showed another part of the photo while zoomed.
        const QList<std::pair<heif_orientation, const char *>> transforms{
            {heif_orientation_normal, "normal"},
            {heif_orientation_rotate_90_cw, "rotate-90"},
            {heif_orientation_rotate_180, "rotate-180"},
            {heif_orientation_rotate_270_cw, "rotate-270"},
            {heif_orientation_flip_horizontally, "mirror"},
            {heif_orientation_flip_vertically, "flip"},
            {heif_orientation_rotate_90_cw_then_flip_horizontally, "rotate-90-mirror"},
            {heif_orientation_rotate_90_cw_then_flip_vertically, "rotate-90-flip"},
        };
        for (const auto &[orientation, name] : transforms) {
            const QString path = dir.filePath(QStringLiteral("padded-%1.heic").arg(name));
            QVERIFY(writeHeifGrid(path, colors, 64, orientation, QSize(120, 100)));
            QImageReader full(path);
            full.setAutoTransform(true);
            const QImage oracle = full.read().convertToFormat(QImage::Format_RGB32);
            if (oracle.isNull())
                QSKIP("no Qt HEIF image plugin for the oracle");
            const QSize size = chitra::region::orientedSize(path);
            QCOMPARE(size, oracle.size());
            // Off-centre, so a shift by the padding moves tile edges through it.
            const QRect r(size.width() / 4, size.height() / 3, size.width() / 2, size.height() / 2);
            const QImage region = chitra::region::decodeRegion(path, r, r.size());
            QCOMPARE(region.size(), r.size());
            QVERIFY2(meanAbsDiff(region, oracle.copy(r)) < 6.0,
                     qPrintable(QStringLiteral("%1: diff %2").arg(name).arg(meanAbsDiff(region, oracle.copy(r)))));
        }
#endif
    }

    // #325 review: starting a slideshow drops the viewer's video and zoomed original, but a
    // download a copy to the clipboard still waits for carries on. After the region decoder
    // tests: asking for an original loads libheif, which they check JPEGs never do.
    void slideshowKeepsACopysDownloadAndDropsTheViewers() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset vid;
            vid.sourceId = "icloud";
            vid.assetId = "vid";
            vid.filename = "vid.mov";
            vid.captureEpochMs = 1760000010000LL;
            vid.localDay = 20251009;
            vid.flags = chitra::FlagVideo;
            chitra::LightAsset pic = vid;
            pic.assetId = "pic";
            pic.filename = "pic.jpg";
            pic.captureEpochMs -= 1000;
            pic.flags = chitra::FlagNone;
            QVERIFY(fixtures::seedAssets(db, "icloud", {vid, pic}));
        }
        const QString log = dir.filePath("commands.log");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd in ('fetch_assets', 'cancel_fetches'):\n"
            "        with open('") + log.toUtf8() + QByteArray("', 'a') as f:\n"
            "            f.write(cmd + ' ' + msg.get('tier', '') + '\\n')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_COMPARE(backend.totalCount(), 2);
        const auto logged = [&] {
            QFile f(log);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts)
                                               : QStringList();
        };

        // The viewer's video is downloading, and a copy of it waits for the same download.
        backend.openViewer(0);
        QTRY_VERIFY(logged().contains("fetch_assets video"));
        QVERIFY(backend.viewerMediaLoading());
        backend.copyAssetToClipboard();
        backend.startSlideshow();
        QVERIFY(backend.slideshowRunning());
        QVERIFY(!backend.viewerMediaLoading());
        backend.stopSlideshow();
        backend.closeViewer();

        // The zoomed photo's original: the slideshow doesn't need it, so it stops. Its request
        // is logged after anything the slideshow above sent.
        backend.openViewer(1);
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalLoading());
        QTRY_VERIFY(logged().contains("fetch_assets original"));
        QVERIFY2(!logged().contains("cancel_fetches video"), qPrintable(logged().join(", ")));
        backend.startSlideshow();
        QVERIFY(!backend.viewerOriginalLoading());
        QTRY_VERIFY2(logged().contains("cancel_fetches original"), qPrintable(logged().join(", ")));
        backend.stopSlideshow();
        backend.closeViewer();

        // Without the copy (a newer one, of the photo, replaced it), the video's download stops.
        backend.copyAssetToClipboard(1);
        backend.openViewer(0);
        QTRY_VERIFY(backend.viewerMediaLoading());
        backend.startSlideshow();
        QTRY_VERIFY2(logged().contains("cancel_fetches video"), qPrintable(logged().join(", ")));
    }

    // #10: zoom asks for the unedited original once. Edited photos never do, and a failure
    // or an offline sidecar leaves no error dialog and does not retry.
    void viewerZoomFetchesOriginalOnceAndSkipsEdited() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset plain;
            plain.sourceId = "icloud";
            plain.assetId = "plain";
            plain.filename = "IMG_0001.HEIC";
            plain.captureEpochMs = 1760000030000LL;
            plain.localDay = 20251009;
            plain.width = 4032;
            plain.height = 3024;
            chitra::LightAsset edited;
            edited.sourceId = "icloud";
            edited.assetId = "edited";
            edited.filename = "IMG_0002.HEIC";
            edited.captureEpochMs = 1760000020000LL;
            edited.localDay = 20251009;
            edited.width = 2048;
            edited.height = 1536;
            edited.flags = chitra::FlagEdited;
            edited.editedChecksum = "edited-deriv";
            chitra::LightAsset bad;
            bad.sourceId = "icloud";
            bad.assetId = "bad";
            bad.filename = "IMG_0003.HEIC";
            bad.captureEpochMs = 1760000010000LL;
            bad.localDay = 20251009;
            bad.width = 4032;
            bad.height = 3024;
            QVERIFY(fixtures::seedAssets(db, "icloud", {plain, edited, bad}));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("icloud|plain", chitra::CacheTier::Display, "jpg", QByteArray("display-plain")).isEmpty());
            QVERIFY(!cache.storeBytes("edited-deriv", chitra::CacheTier::Display, "jpg", QByteArray("display-edited")).isEmpty());
            QVERIFY(!cache.storeBytes("icloud|bad", chitra::CacheTier::Display, "jpg", QByteArray("display-bad")).isEmpty());
        }
        QVERIFY(execSql(dir.filePath("data/catalog.db"),
                        "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edited-deriv' "
                        "WHERE asset_id = 'edited';"));

        const QString logPath = dir.filePath("cache/fetches.log");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "log_path = cache_dir / 'fetches.log'\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "def note(line):\n"
            "    with log_path.open('a') as f:\n"
            "        f.write(line + '\\n')\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        tier = msg.get('tier')\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            note(tier + ' ' + aid + ' ' + msg.get('priority', ''))\n"
            "            if tier != 'original':\n"
            "                continue\n"
            "            if aid == 'bad':\n"
            "                emit({'event': 'asset_failed', 'asset_id': aid, 'tier': 'original', 'reason': 'CDN said no'})\n"
            "                continue\n"
            "            rel = 'original/aa/bb/' + aid + '.jpg'\n"
            "            p = cache_dir / rel\n"
            "            p.parent.mkdir(parents=True, exist_ok=True)\n"
            "            p.write_bytes(b'original-' + aid.encode())\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'original', 'cache_key': 'icloud|' + aid, 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 3);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        const auto fetchLines = [&] {
            return QString::fromUtf8(readFile(logPath)).split('\n', Qt::SkipEmptyParts);
        };
        const auto originalCount = [&](const QString &id) {
            int n = 0;
            for (const QString &line : fetchLines())
                if (line.startsWith(QStringLiteral("original ") + id + QLatin1Char(' ')))
                    ++n;
            return n;
        };

        // A zoomed region that asks for an uncached original decodes the display image and
        // never starts the download itself: only requestViewerOriginal() can, and cancel it.
        {
            std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
            const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
            const auto resp = requestImage(provider.get(),
                                           QStringLiteral("region/icloud%7Cbad?s=original&x=0&y=0&w=0.5&h=0.5"),
                                           QSize(64, 64));
            QVERIFY(resp);
            QTest::qWait(150);
            QCOMPARE(originalCount(QStringLiteral("bad")), 0);
        }

        // Newest first: plain, edited, bad.
        backend.openViewer(0);
        QCOMPARE(backend.viewerAsset().value(QStringLiteral("assetId")).toString(), QString("plain"));
        QVERIFY(!backend.viewerOriginalLoading());
        backend.requestViewerOriginal();
        // Still checking the cache off the GUI thread: a repeat must not queue a second fetch.
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalLoading() || backend.viewerOriginalReady());
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalReady());
        QVERIFY(!backend.viewerOriginalLoading());
        QCOMPARE(backend.errorMessage(), QString());
        QCOMPARE(originalCount(QStringLiteral("plain")), 1);
        backend.requestViewerOriginal();
        QTest::qWait(150);
        QCOMPARE(originalCount(QStringLiteral("plain")), 1);

        backend.stepViewer(1);
        QCOMPARE(backend.viewerAsset().value(QStringLiteral("assetId")).toString(), QString("edited"));
        QVERIFY(!backend.viewerOriginalLoading());
        backend.requestViewerOriginal();
        QTest::qWait(150);
        QCOMPARE(originalCount(QStringLiteral("edited")), 0);
        QVERIFY(!backend.viewerOriginalLoading());
        QVERIFY(!backend.viewerOriginalReady());

        backend.stepViewer(1);
        QCOMPARE(backend.viewerAsset().value(QStringLiteral("assetId")).toString(), QString("bad"));
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalFailed());
        QVERIFY(!backend.viewerOriginalLoading());
        QCOMPARE(backend.errorMessage(), QString());
        QCOMPARE(originalCount(QStringLiteral("bad")), 1);
        backend.requestViewerOriginal();
        QTest::qWait(150);
        QCOMPARE(originalCount(QStringLiteral("bad")), 1);

        backend.closeViewer();

        // Offline, and the original is not already cached: the request fails without a dialog.
        chitra::Backend offline(backendOptions(dir), &picker);
        offline.openViewer(2);
        QCOMPARE(offline.viewerAsset().value(QStringLiteral("assetId")).toString(), QString("bad"));
        offline.requestViewerOriginal();
        QTRY_VERIFY(offline.viewerOriginalFailed());
        QVERIFY(!offline.viewerOriginalLoading());
        QCOMPARE(offline.errorMessage(), QString());
    }

    // #537: viewer read-ahead and InfoPanel EXIF fallback read editedChecksum/originalChecksum
    // from SQLite on their workers even though GridPhoto::toLightAsset() omits them.
    void workerChecksumLookupsCoverReadAheadAndInfoExif() {
        using chitra::CacheTier;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("cache")));
        const QByteArray plainThumb = tinyJpeg(); // no EXIF
        const QByteArray exifDisplay = jpegWithApp1(tinyJpeg(), iphoneExifTiff(true));
        const QString dbPath = dir.filePath("data/catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset first = lightAsset("first", 20261209, 1765000003000LL);
            first.sourceId = "icloud";
            first.filename = "IMG_1.JPG";
            chitra::LightAsset edited = lightAsset("edited", 20261209, 1765000002000LL);
            edited.sourceId = "icloud";
            edited.filename = "IMG_2.JPG";
            edited.flags = chitra::FlagEdited;
            edited.thumbChecksum = "th_edited";
            edited.originalChecksum = "orig_edited";
            // Unedited photo with a medium/display checksum (records.py populates edited_checksum
            // even when has_adjustments = 0): read-ahead must decode it without re-fetching.
            chitra::LightAsset uneditedWithCs = lightAsset("unedited_cs", 20261209, 1765000001000LL);
            uneditedWithCs.sourceId = "icloud";
            uneditedWithCs.filename = "IMG_3.JPG";
            uneditedWithCs.originalChecksum = "orig_unedited";
            chitra::LightAsset fb = lightAsset("fallback", 20261208, 1764900000000LL);
            fb.sourceId = "icloud";
            fb.filename = "IMG_FB.JPG";
            fb.originalChecksum = "missing_orig_cs";
            QVERIFY(fixtures::seedAssets(db, "icloud", {first, edited, uneditedWithCs, fb}));
            QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_cs' WHERE asset_id = 'edited';"));
            QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 0, edited_checksum = 'unedited_disp_cs' WHERE asset_id = 'unedited_cs';"));
            QVERIFY(execSql(dbPath, "UPDATE assets SET edited_checksum = 'missing_disp_cs' WHERE asset_id = 'fallback';"));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("icloud|first", CacheTier::Display, "jpg", plainThumb).isEmpty());
            QVERIFY(!cache.storeBytes("th_edited", CacheTier::Thumb, "jpg", plainThumb).isEmpty());
            QVERIFY(!cache.storeBytes("edit_cs", CacheTier::Display, "jpg", exifDisplay).isEmpty());
            QVERIFY(!cache.storeBytes("unedited_disp_cs", CacheTier::Display, "jpg", plainThumb).isEmpty());

            // Also verify lookupViewerPaths falls back to composite-key rows when a checksum-keyed
            // file is missing on disk.
            const QString missingDisp = cache.storeBytes("missing_disp_cs", CacheTier::Display, "jpg", plainThumb);
            const QString fallbackDisp = cache.storeBytes("icloud|fallback", CacheTier::Display, "jpg", plainThumb);
            const QString missingOrig = cache.storeBytes("missing_orig_cs", CacheTier::Original, "jpg", plainThumb);
            const QString fallbackOrig = cache.storeBytes("icloud|fallback", CacheTier::Original, "jpg", plainThumb);
            QVERIFY(!missingDisp.isEmpty() && !fallbackDisp.isEmpty() && !missingOrig.isEmpty() && !fallbackOrig.isEmpty());
            QVERIFY(QFile::remove(missingDisp));
            QVERIFY(QFile::remove(missingOrig));
            const auto fbPaths = cache.lookupViewerPaths("icloud", "fallback");
            QCOMPARE(fbPaths.displayPath, fallbackDisp);
            QCOMPARE(fbPaths.displayKey, QString("icloud|fallback"));
            QCOMPARE(fbPaths.originalPath, fallbackOrig);
            QCOMPARE(fbPaths.originalKey, QString("icloud|fallback"));
            QVERIFY(execSql(dbPath, "DELETE FROM assets WHERE asset_id = 'fallback';"));
        }

        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 3);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        // Open photo 0 and let viewer read-ahead decode neighbour 1 (cached only under edit_cs).
        backend.openViewer(0);
        const QString firstUrl = backend.viewerAsset().value("displayUrl").toString();
        const QString firstId = QUrl(firstUrl).toString(QUrl::RemoveScheme | QUrl::RemoveAuthority).mid(1);
        const auto firstResp = requestImage(provider.get(), firstId, QSize(16, 12));
        QVERIFY(firstResp && firstResp->errorString().isEmpty());
        QTRY_VERIFY(!backend.viewerReadAheadPending());
        const qint64 bytesAfterFirstReadAhead = provider->displayCacheBytes();
        QVERIFY(bytesAfterFirstReadAhead > firstResp->textureFactory()->image().sizeInBytes());

        backend.info()->setOpen(true);
        // Step onto photo 1: InfoPanel falls back from the EXIF-less thumb to edit_cs display JPEG,
        // and read-ahead decodes unedited photo 2 from its checksum-keyed Display JPEG.
        backend.stepViewer(1);
        QTRY_COMPARE(backend.info()->details().value("camera").toString(), QString("Apple iPhone 16 Pro"));
        QTRY_VERIFY(!backend.viewerReadAheadPending());
        QVERIFY(provider->displayCacheBytes() > bytesAfterFirstReadAhead);
        backend.closeViewer();
    }
};

CHITRA_TEST_CLASS(MediaTests)

#include "chitra_tests_media.moc"
