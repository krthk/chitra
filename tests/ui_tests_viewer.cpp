// Click-through UI tests: viewer. Run with `chitra_ui_tests ViewerUiTests [testFunction...]`.
#include "ui_test_support.h"
#include "infopanel.h"
#include "maptileprovider.h"
#include "thumbimageprovider.h"

// Records every tile the QML asks for (ids look like "dark/11/1817/1568") and answers at once with a
// colour that tells the tiles apart. Requests arrive on Qt's image-reader thread.
class RecordingMapTiles : public QQuickAsyncImageProvider {
public:
    static QColor colorOf(int x, int y) { return QColor((x * 7) % 256, (y * 13) % 256, 128); }

    QStringList requests() const {
        QMutexLocker lock(&m_mutex);
        return m_requested;
    }
    void clear() {
        QMutexLocker lock(&m_mutex);
        m_requested.clear();
    }

    QQuickImageResponse *requestImageResponse(const QString &id, const QSize &) override {
        {
            QMutexLocker lock(&m_mutex);
            m_requested.append(id);
        }
        auto *response = new chitra::MapTileResponse(nullptr, id);
        QImage image(16, 16, QImage::Format_RGB32);
        image.fill(colorOf(id.section('/', 2, 2).toInt(), id.section('/', 3, 3).toInt()));
        // Delivered on the response's own thread, and dropped if a cancel deletes it first.
        QMetaObject::invokeMethod(response, [response, image] { response->finishWithImage(image); },
                                  Qt::QueuedConnection);
        return response;
    }

private:
    mutable QMutex m_mutex;
    QStringList m_requested;
};

class ViewerUiTests : public UiTestBase {
    Q_OBJECT

private slots:
    // 7. In-app video & Live Photo playback: lazy Loader, play/pause/mute/frame-step, offline fallback,
    //    Live Photo button + Shift+Space + auto-return on end-of-clip + press-and-hold.
    void videoStreamsBeforeCompleteDownloadAndShowsBuffering() {
        UiHarness ui;
        const QString clip = ui.dir.filePath("medium.mp4");
        QProcess encode;
        encode.start(QStandardPaths::findExecutable("ffmpeg"), {"-y", "-loglevel", "error", "-f", "lavfi",
                     "-i", "color=c=0x20d040:s=160x120:r=15:d=10", "-c:v", "mpeg4", "-movflags", "+faststart", clip});
        QVERIFY(encode.waitForFinished(15000));
        QCOMPARE(encode.exitCode(), 0);
        {
            QFile file(clip);
            QVERIFY(file.open(QIODevice::Append));
            // A valid free box makes the resource large while keeping known pixels cheap.
            QVERIFY(file.write(QByteArray::fromHex("0100000866726565")) == 8);
            QCOMPARE(file.write(QByteArray(16 * 1024 * 1024, '\0')), 16 * 1024 * 1024);
        }
        const QString start = ui.dir.filePath("start");
        const QString finish = ui.dir.filePath("finish");
        const QString counter = ui.dir.filePath("bytes");
        const QString mock = ui.dir.filePath("stream-sync");
        const QString helper = QFINDTESTDATA("../tests/stream_sidecar.py");
        QVERIFY(!helper.isEmpty());
        const QByteArray script = QStringLiteral(
            "#!/usr/bin/env python3\nimport runpy, sys\n"
            "sys.argv += ['--clip', '%1', '--counter', '%2', '--start', '%3', '--finish', '%4']\n"
            "runpy.run_path('%5', run_name='__main__')\n").arg(clip, counter, start, finish, helper).toUtf8();
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("streamed-video", "en", false, [&](const QString &data, const QString &root) {
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud", "{}", 0, 0}))
                return false;
            chitra::LightAsset asset;
            asset.sourceId = "icloud"; asset.assetId = "stream"; asset.filename = "SYNTHETIC.MOV";
            asset.captureEpochMs = 1796800004000LL; asset.localDay = 20261209;
            asset.width = 160; asset.height = 120; asset.flags = chitra::FlagVideo; asset.thumbChecksum = "poster";
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            QImage poster(160, 120, QImage::Format_RGB32); poster.fill(QColor("#2060c8"));
            QByteArray bytes; QBuffer buffer(&bytes); buffer.open(QIODevice::WriteOnly); poster.save(&buffer, "PNG");
            return fixtures::seedAssets(db, "icloud", {asset})
                && !cache.storeBytes("poster", chitra::CacheTier::Thumb, "png", bytes).isEmpty()
                && !cache.storeBytes("icloud|stream", chitra::CacheTier::Display, "png", bytes).isEmpty();
        }, mock, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|stream"));
        doubleClick(ui.window, ui.visibleTile("icloud|stream"));
        QTRY_VERIFY(ui.backend->viewerMediaUrl().startsWith("http://127.0.0.1:"));
        QQuickItem *player = nullptr;
        QTRY_VERIFY((player = named(ui.root, "videoPlayerView")));
        // Buffering uses the single unified corner status pill above video controls, not a duplicate pill.
        QVERIFY(!named(player, "videoBufferingStatus"));
        auto *canvas = named(ui.root, "viewerCanvas");
        auto *pill = named(ui.root, "viewerMediaStatusPill");
        auto *label = named(ui.root, "viewerMediaStatusLabel");
        auto *controlsBar = named(player, "videoControlsBar");
        QVERIFY(canvas && pill && label && controlsBar);
        QTRY_VERIFY(pill->isVisible());
        QTRY_VERIFY(label->property("text").toString().contains(QStringLiteral("Buffering")));
        settle(ui.window);
        const QRectF canvasRect = canvas->mapRectToScene(canvas->boundingRect());
        const QRectF pillRect = pill->mapRectToScene(pill->boundingRect());
        const QRectF controlsRect = controlsBar->mapRectToScene(controlsBar->boundingRect());
        QVERIFY2(pillRect.left() > canvasRect.center().x() && pillRect.bottom() <= controlsRect.top(),
                 qPrintable(QString("pill %1,%2 %3x%4 vs controls top %5")
                                .arg(pillRect.x()).arg(pillRect.y()).arg(pillRect.width())
                                .arg(pillRect.height()).arg(controlsRect.top())));
        QVERIFY(!pillRect.intersects(controlsRect));
        QVERIFY(!pillRect.contains(canvasRect.center()));
        QVERIFY(!player->property("showingFrame").toBool());
        QVERIFY(writeFile(start, "ready"));
        QTRY_VERIFY_WITH_TIMEOUT(player->property("positionMs").toInt() > 0, 10000);
        QTRY_VERIFY(player->property("showingFrame").toBool());
        QTRY_VERIFY(!pill->isVisible());
        QFile bytesFile(counter); QVERIFY(bytesFile.open(QIODevice::ReadOnly));
        qint64 transferred = 0;
        for (const auto &line : bytesFile.readAll().split('\n')) transferred += line.toLongLong();
        QVERIFY(transferred > 0 && transferred < QFileInfo(clip).size());
        auto showsGreen = [&](QQuickItem *view) {
            auto *output = named(view, "videoOutput");
            if (!output)
                return false;
            const QPointF center = output->mapToScene(QPointF(output->width() / 2, output->height() / 2));
            const QImage frame = grabScene(ui.window);
            return isGreenPixel(frame.pixelColor((center * frame.devicePixelRatio()).toPoint()));
        };
        if (!isOffscreenPlatform()) {
            QTRY_VERIFY_WITH_TIMEOUT(showsGreen(player), 5000);
            QVERIFY(ui.snapshot("first-frame"));
        }

        // Closing before the download is complete leaves nothing in the cache. The sidecar marks
        // close_video as handled with a later event on the same pipe.
        const QString videos = ui.dir.filePath("cache/videos");
        auto cachedFiles = [&] {
            QStringList found;
            QDirIterator it(videos, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext())
                found << it.next();
            return found;
        };
        QTest::keyClick(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QTRY_COMPARE(ui.backend->syncSynced(), 50);
        QVERIFY2(cachedFiles().isEmpty(), qPrintable(cachedFiles().join(", ")));

        // Reopen: it streams again. Seek ahead, then let the download finish while it plays.
        doubleClick(ui.window, ui.visibleTile("icloud|stream"));
        QTRY_VERIFY(ui.backend->viewerMediaUrl().startsWith("http://127.0.0.1:"));
        const QString streamUrl = ui.backend->viewerMediaUrl();
        QTRY_VERIFY((player = named(ui.root, "videoPlayerView")));
        QTRY_VERIFY_WITH_TIMEOUT(player->property("positionMs").toInt() > 0, 10000);
        QVERIFY(QMetaObject::invokeMethod(player, "seekBy", Q_ARG(QVariant, QVariant(3000))));
        // The player reports the seek target at once, but until a frame after it plays, a position
        // from before the seek can still come in (#676): wait for playback to move past the target.
        const int seekTarget = player->property("positionMs").toInt();
        QVERIFY(seekTarget >= 3000);
        QTRY_VERIFY(player->property("positionMs").toInt() > seekTarget);
        QVERIFY(!QFileInfo::exists(ui.dir.filePath("cache/videos/stream.mp4")));
        QVERIFY(writeFile(finish, "ready"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->syncSynced(), 77, 15000); // after the app handled asset_ready
        QCOMPARE(QFileInfo(ui.dir.filePath("cache/videos/stream.mp4")).size(), QFileInfo(clip).size());
        // Playback was neither restarted nor swapped to the file.
        QCOMPARE(ui.backend->viewerMediaUrl(), streamUrl);
        QCOMPARE(named(ui.root, "videoPlayerView"), player);
        QCOMPARE(player->property("mediaSource").toUrl().toString(), streamUrl);
        QVERIFY(player->property("positionMs").toInt() >= 3000);

        // The next open plays the cached file and asks the sidecar for nothing.
        QTest::keyClick(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        doubleClick(ui.window, ui.visibleTile("icloud|stream"));
        QTRY_VERIFY(ui.backend->viewerMediaUrl().startsWith("file:"));
        QVERIFY(ui.backend->viewerMediaUrl().endsWith("/cache/videos/stream.mp4"));
        QTRY_VERIFY((player = named(ui.root, "videoPlayerView")));
        QTRY_VERIFY_WITH_TIMEOUT(player->property("positionMs").toInt() > 0, 10000);
        QTRY_VERIFY(player->property("showingFrame").toBool());
        if (!isOffscreenPlatform())
            QTRY_VERIFY_WITH_TIMEOUT(showsGreen(player), 5000);
        // sync_start is answered with 100 + the open_video commands received so far (two).
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->syncSynced(), 102);
    }

    void videoAndLivePhotoViewerPlayback() {
        const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
        QVERIFY2(!ffmpegBin.isEmpty(), "ffmpeg is required (dependency of qt6-multimedia-ffmpeg)");

        auto makeTestMp4 = [&](const QString &outPath, const QString &colorHex, const QString &durationSec,
                               const QString &size) {
            QProcess p;
            p.start(ffmpegBin, {
                QStringLiteral("-y"),
                QStringLiteral("-loglevel"), QStringLiteral("error"),
                QStringLiteral("-f"), QStringLiteral("lavfi"),
                QStringLiteral("-i"), QStringLiteral("color=c=%1:s=%2:r=15:d=%3").arg(colorHex, size, durationSec),
                QStringLiteral("-c:v"), QStringLiteral("mpeg4"),
                QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
                QStringLiteral("-movflags"), QStringLiteral("+faststart"),
                outPath,
            });
            return p.waitForFinished(15000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0
                && QFileInfo(outPath).size() > 0;
        };

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });

        const QString vidMp4Path = ui.dir.filePath("sample_video.mp4");
        const QString liveMp4Path = ui.dir.filePath("sample_live.mp4");
        const QString heldMp4Path = ui.dir.filePath("sample_held.mp4");
        QVERIFY(makeTestMp4(vidMp4Path, QStringLiteral("0x1e88e5"), QStringLiteral("3.0"), QStringLiteral("160x120")));
        // Real motion clips are often cropped differently from their still: square clip, 4:3 still.
        QVERIFY(makeTestMp4(liveMp4Path, QStringLiteral("0xd81b60"), QStringLiteral("2.0"), QStringLiteral("120x120")));
        // The still rightly returns when a clip ends, so the clip held below must outlast a stall of
        // a busy machine: a 2 s one could end before the test had looked at the screen once.
        QVERIFY(makeTestMp4(heldMp4Path, QStringLiteral("0xd81b60"), QStringLiteral("60.0"), QStringLiteral("120x120")));

        QFile vidFile(vidMp4Path);
        QVERIFY(vidFile.open(QIODevice::ReadOnly));
        const QByteArray vidBytes = vidFile.readAll();
        QFile liveFile(liveMp4Path);
        QVERIFY(liveFile.open(QIODevice::ReadOnly));
        const QByteArray liveBytes = liveFile.readAll();
        QFile heldFile(heldMp4Path);
        QVERIFY(heldFile.open(QIODevice::ReadOnly));
        const QByteArray heldBytes = heldFile.readAll();

        QVERIFY(ui.init("video-live-playback", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            chitra::SourceInfo icloud{"icloud", "icloud", "iCloud Photos", "{}", 0, 0};
            if (!db.upsertSource(icloud))
                return false;

            auto solidPngBytes = [](const QColor &c) {
                QImage img(160, 120, QImage::Format_RGB32);
                img.fill(c);
                QByteArray bytes;
                QBuffer buf(&bytes);
                buf.open(QIODevice::WriteOnly);
                img.save(&buf, "PNG");
                return bytes;
            };
            const QByteArray posterBlue = solidPngBytes(QColor("#2060c8"));
            const QByteArray posterRed = solidPngBytes(QColor("#c83030"));
            const QByteArray liveGreen = solidPngBytes(QColor("#2e8b57"));
            const QByteArray stillAmber = solidPngBytes(QColor("#c88a20"));

            QVector<chitra::LightAsset> assets;
            auto addCloud = [&](const QString &id, const QString &name, qint64 ts, quint8 flags,
                                const QByteArray &imgBytes, const QByteArray *videoClip) -> bool {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = id;
                a.filename = name;
                a.captureEpochMs = ts;
                a.localDay = 20261209;
                a.width = 160;
                a.height = 120;
                a.flags = flags;
                a.thumbChecksum = "th_" + id;
                assets.push_back(a);
                if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", imgBytes).isEmpty())
                    return false;
                if (cache.storeBytes(a.compositeKey(), chitra::CacheTier::Display, "png", imgBytes).isEmpty())
                    return false;
                if (videoClip && cache.storeBytes(a.compositeKey(), chitra::CacheTier::Video, "mp4", *videoClip).isEmpty())
                    return false;
                return true;
            };

            if (!addCloud("vid-cached", "CLIP_01.MP4", 1796800004000LL, chitra::FlagVideo, posterBlue, &vidBytes))
                return false;
            if (!addCloud("vid-offline", "OFFLINE_02.MOV", 1796800003000LL, chitra::FlagVideo, posterRed, nullptr))
                return false;
            if (!addCloud("live-cached", "LIVE_03.HEIC", 1796800002000LL, chitra::FlagLivePhoto, liveGreen, &liveBytes))
                return false;
            if (!addCloud("live-held", "LIVE_04.HEIC", 1796800001000LL, chitra::FlagLivePhoto, liveGreen, &heldBytes))
                return false;
            if (!addCloud("still-05", "STILL_05.JPG", 1796800000000LL, chitra::FlagNone, stillAmber, nullptr))
                return false;
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;

            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id IN ('live-cached', 'live-held');",
                                        nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        }));

        // Before opening any video/Live Photo, the QtMultimedia Loader MUST stay inactive (zero startup cost).
        auto *loader = named(ui.root, "videoPlayerLoader");
        QVERIFY(loader);
        QVERIFY(!loader->property("active").toBool());

        // 1. Open cached video (index 0) via real double-click on the grid tile.
        QTRY_VERIFY(ui.visibleTile("icloud|vid-cached") != nullptr);
        doubleClick(ui.window, ui.visibleTile("icloud|vid-cached"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("vid-cached"));
        QTRY_VERIFY(loader->property("active").toBool());

        QQuickItem *playerView = nullptr;
        QTRY_VERIFY((playerView = named(ui.root, "videoPlayerView")) != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(playerView->property("playing").toBool(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(playerView->property("durationMs").toInt() > 0, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(playerView->property("frameReady").toBool(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(playerView->property("positionMs").toInt() > 0, 5000);

        auto *controlsBar = named(playerView, "videoControlsBar");
        auto *playPauseBtn = named(playerView, "videoPlayPauseButton");
        auto *seekSlider = named(playerView, "videoSeekSlider");
        auto *muteBtn = named(playerView, "videoMuteButton");
        QVERIFY(controlsBar && controlsBar->isVisible() && inViewport(controlsBar, ui.root));
        QVERIFY(playPauseBtn && playPauseBtn->isVisible() && inViewport(playPauseBtn, ui.root));
        QVERIFY(seekSlider && seekSlider->isVisible() && inViewport(seekSlider, ui.root));
        QVERIFY(muteBtn && muteBtn->isVisible() && inViewport(muteBtn, ui.root));
        QVERIFY(ui.snapshot("video-viewer"));

        // Space pauses and resumes video playback (does NOT close the viewer!).
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(playerView->property("paused").toBool());
        QVERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(playerView->property("playing").toBool());

        // M mutes, clicking Mute button unmutes.
        QVERIFY(!playerView->property("muted").toBool());
        pressChar(ui.window, 'M');
        QTRY_VERIFY(playerView->property("muted").toBool());
        click(ui.window, muteBtn);
        QTRY_VERIFY(!playerView->property("muted").toBool());

        // '.' pauses and steps a frame forward.
        const int beforeStep = playerView->property("positionMs").toInt();
        pressChar(ui.window, '.');
        QTRY_VERIFY(playerView->property("paused").toBool());
        QVERIFY(playerView->property("positionMs").toInt() >= beforeStep);

        // 2. Step to offline uncached video (index 1): Loader unloads, non-blocking status pill + Retry appear.
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("vid-offline"));
        QTRY_VERIFY(!loader->property("active").toBool());
        auto *statusPill = named(ui.root, "viewerMediaStatusPill");
        auto *retryBtn = named(ui.root, "viewerMediaRetryButton");
        // The viewer looks for the clip on a pool thread (#612), so the error comes a moment later.
        QVERIFY(statusPill && retryBtn);
        QTRY_VERIFY(statusPill->isVisible() && inViewport(statusPill, ui.root));
        QVERIFY(retryBtn->isVisible() && inViewport(retryBtn, ui.root));
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(viewerImg);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);

        // 3. Step to cached Live Photo (index 2): Loader stays inactive until user triggers playback.
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("live-cached"));
        QVERIFY(!loader->property("active").toBool());
        QVERIFY(!ui.backend->viewerLivePlaying());
        auto *liveBtn = named(ui.root, "viewerLiveButton");
        QVERIFY(liveBtn && liveBtn->isVisible() && inViewport(liveBtn, ui.root));
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        QVERIFY(ui.snapshot("live-photo-still"));

        // Click LIVE button -> plays the 2 s Live Photo clip, then automatically returns to still on end.
        click(ui.window, liveBtn);
        QTRY_VERIFY(ui.backend->viewerLivePlaying());
        QTRY_VERIFY(loader->property("active").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerLivePlaying(), 5000);
        QTRY_VERIFY(!loader->property("active").toBool());

        // Shift+Space triggers Live Photo playback as well.
        QTest::keyClick(ui.window, Qt::Key_Space, Qt::ShiftModifier);
        QTRY_VERIFY(ui.backend->viewerLivePlaying());
        QTRY_VERIFY(loader->property("active").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerLivePlaying(), 5000);

        // 4. Step to the Live Photo with the long clip (index 3): press-and-hold on viewerLiveHoldArea
        // starts playback and stops on release.
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("live-held"));
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        auto *holdArea = named(ui.root, "viewerLiveHoldArea");
        QVERIFY(holdArea);
        const QPoint center = holdArea->mapToScene(QPointF(holdArea->width() / 2.0, holdArea->height() / 2.0)).toPoint();
        // A point inside the still but left of the square clip once both are fitted to the viewer.
        auto *zoom = named(ui.root, "viewerZoom");
        QVERIFY(zoom);
        const qreal fit = zoom->property("zoomScale").toReal();
        const QPoint stillEdge = zoom->mapToScene(QPointF(zoom->property("originX").toReal() + 8 * fit,
                                                          zoom->property("originY").toReal() + 30 * fit)).toPoint();
        auto pixel = [&](const QPoint &at) {
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor(at * frame.devicePixelRatio());
        };
        auto isStill = [](const QColor &c) { return c.green() > 110 && c.red() < 80 && c.blue() < 120; };
        QTRY_VERIFY(isStill(pixel(stillEdge)));

        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, center);
        QTRY_VERIFY(ui.backend->viewerLivePlaying());
        QTRY_VERIFY((playerView = named(ui.root, "videoPlayerView")) != nullptr);
        QTRY_VERIFY(playerView->property("showingFrame").toBool());
        // From the clip's first frame on, nothing of the still may frame it. (The offscreen renderer
        // draws no video frames, so the oracle is that the still's pixels are gone.)
        QVERIFY(!isStill(pixel(stillEdge)));
        QVERIFY(ui.snapshot("live-photo-playing"));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, center);
        QTRY_VERIFY(!ui.backend->viewerLivePlaying());
        QTRY_VERIFY(!loader->property("active").toBool());
        QTRY_VERIFY(isStill(pixel(stillEdge)));

        // 5. Step to plain still photo (index 4) and close viewer with Space (still quick-look close works!).
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("still-05"));
        QVERIFY(!liveBtn->isVisible());
        QVERIFY(!loader->property("active").toBool());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY(!loader->property("active").toBool());

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #50: the media player must not outlive the viewer. After a video or a Live Photo clip,
    // closing the viewer or stepping to a still leaves no player object and no decoder threads,
    // and playback still works on the next open. (Memory is not asserted; see the loop.)
    void videoPlayerIsReleasedAfterViewer() {
        const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
        QVERIFY2(!ffmpegBin.isEmpty(), "ffmpeg is required (dependency of qt6-multimedia-ffmpeg)");

        UiHarness ui;
        const QString mp4Path = ui.dir.filePath("clip.mp4");
        {
            QProcess p;
            p.start(ffmpegBin, {"-y", "-loglevel", "error", "-f", "lavfi", "-i",
                                "color=c=0x1e88e5:s=160x120:r=15:d=2.0", "-c:v", "mpeg4",
                                "-pix_fmt", "yuv420p", "-movflags", "+faststart", mp4Path});
            QVERIFY(p.waitForFinished(15000) && p.exitCode() == 0);
        }
        QFile clip(mp4Path);
        QVERIFY(clip.open(QIODevice::ReadOnly));
        const QByteArray clipBytes = clip.readAll();

        QVERIFY(ui.init("video-released", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            if (!db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            QImage img(160, 120, QImage::Format_RGB32);
            img.fill(QColor("#2060c8"));
            QByteArray png;
            QBuffer buf(&png);
            buf.open(QIODevice::WriteOnly);
            img.save(&buf, "PNG");

            QVector<chitra::LightAsset> assets;
            const struct { const char *id; quint8 flags; bool clipCached; } rows[] = {
                {"vid", chitra::FlagVideo, true},
                {"live", chitra::FlagLivePhoto, true},
                {"still", chitra::FlagNone, false},
            };
            qint64 ts = 1796800004000LL;
            for (const auto &r : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = r.id;
                a.filename = QString("%1.X").arg(r.id);
                a.captureEpochMs = ts -= 1000;
                a.localDay = 20261209;
                a.width = 160;
                a.height = 120;
                a.flags = r.flags;
                a.thumbChecksum = QString("th_") + r.id;
                assets.push_back(a);
                if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png).isEmpty()
                    || cache.storeBytes(a.compositeKey(), chitra::CacheTier::Display, "png", png).isEmpty()
                    || (r.clipCached
                        && cache.storeBytes(a.compositeKey(), chitra::CacheTier::Video, "mp4", clipBytes).isEmpty()))
                    return false;
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 'live';",
                                        nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        }));

        // Threads of the Qt FFmpeg media backend: QFFmpeg::Demuxe/Stream/VideoR and the codec's
        // "av:<codec>:..." workers. libcuda's own event thread ("cuda0000...") and PipeWire's are
        // not counted: the driver and audio libraries start them on first use and keep them for
        // the life of the process, whatever Chitra does.
        auto mediaThreads = [] {
            QStringList names;
            const auto tasks = QDir("/proc/self/task").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QString &t : tasks) {
                QFile f("/proc/self/task/" + t + "/comm");
                if (f.open(QIODevice::ReadOnly)) {
                    const QString n = QString::fromUtf8(f.readAll()).trimmed();
                    if (n.startsWith("QFFmpeg") || n.startsWith("av:"))
                        names << n;
                }
            }
            return names;
        };
        // named() sees only visual items, so the MediaPlayer is tracked by pointer instead.
        QPointer<QObject> player;
        auto released = [&] {
            return player.isNull() && !named(ui.root, "videoPlayerView")
                && !named(ui.root, "videoPlayerLoader")->property("item").value<QObject *>()
                && !named(ui.root, "videoPlayerLoader")->property("active").toBool();
        };
        QTRY_VERIFY(ui.visibleTile("icloud|vid") != nullptr);
        auto *loader = named(ui.root, "videoPlayerLoader");
        QVERIFY(loader && released());

        auto play = [&](int index, bool live) {
            ui.backend->openViewer(index);
            QTRY_VERIFY(ui.backend->viewerOpen());
            if (live) {
                ui.backend->startLivePhotoPlayback();
                QTRY_VERIFY(ui.backend->viewerLivePlaying());
            }
            QTRY_VERIFY(loader->property("active").toBool());
            QQuickItem *view = nullptr;
            QTRY_VERIFY((view = named(ui.root, "videoPlayerView")) != nullptr);
            player = view->findChild<QObject *>("mediaPlayer");
            QVERIFY(player);
            QTRY_VERIFY_WITH_TIMEOUT(view->property("playing").toBool(), 5000);
            QTRY_VERIFY_WITH_TIMEOUT(view->property("positionMs").toInt() > 0, 5000);
        };

        // Video -> close; Live Photo -> close; video -> step to a still. Repeated: a leak
        // would show as a player or threads left behind. (Memory is not asserted: the allocator
        // keeps freed pages for a while, which a leak check can't tell from a leak.)
        for (int i = 0; i < 3; ++i) {
            play(0, false);
            if (i == 0)
                QVERIFY(!mediaThreads().isEmpty()); // the probe really sees playback threads
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!ui.backend->viewerOpen());
            QTRY_VERIFY_WITH_TIMEOUT(released(), 5000);
            QTRY_VERIFY_WITH_TIMEOUT(mediaThreads().isEmpty(), 5000);

            play(1, true);
            ui.backend->closeViewer();
            QTRY_VERIFY(!ui.backend->viewerOpen());
            QTRY_VERIFY_WITH_TIMEOUT(released(), 5000);
            QTRY_VERIFY_WITH_TIMEOUT(mediaThreads().isEmpty(), 5000);

            play(0, false);
            ui.backend->openViewer(2); // step from the video to a still
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("still"));
            QTRY_VERIFY_WITH_TIMEOUT(released(), 5000);
            QTRY_VERIFY_WITH_TIMEOUT(mediaThreads().isEmpty(), 5000);
            ui.backend->closeViewer();
            QTRY_VERIFY(!ui.backend->viewerOpen());
            QTRY_VERIFY_WITH_TIMEOUT(mediaThreads().isEmpty(), 5000); // demuxer and decoders are gone
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Videos start muted (#281): the player's AudioOutput, for a video and a Live Photo, with
    // the setting at its default, in config.toml, in the environment and changed live. The
    // viewer's own mute choice outlasts the setting.
    void videosStartMutedSetting_data() {
        QTest::addColumn<QByteArray>("config");
        QTest::addColumn<QByteArray>("env");
        QTest::addColumn<bool>("startsMuted");
        QTest::newRow("default") << QByteArray() << QByteArray() << false;
        QTest::newRow("config") << QByteArray("[viewer]\nvideos_start_muted = true\n") << QByteArray() << true;
        QTest::newRow("env") << QByteArray() << QByteArray("1") << true;
        QTest::newRow("env-locks-config-off") << QByteArray("[viewer]\nvideos_start_muted = true\n")
                                              << QByteArray("0") << false;
    }

    void videosStartMutedSetting() {
        QFETCH(QByteArray, config);
        QFETCH(QByteArray, env);
        QFETCH(bool, startsMuted);
        const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
        QVERIFY2(!ffmpegBin.isEmpty(), "ffmpeg is required (dependency of qt6-multimedia-ffmpeg)");
        // The row decides the environment, whatever the caller exported; put it back afterwards.
        const bool hadEnv = qEnvironmentVariableIsSet("CHITRA_VIDEOS_START_MUTED");
        const QByteArray oldEnv = qgetenv("CHITRA_VIDEOS_START_MUTED");
        if (env.isEmpty())
            qunsetenv("CHITRA_VIDEOS_START_MUTED");
        else
            qputenv("CHITRA_VIDEOS_START_MUTED", env);
        const auto restoreEnv = qScopeGuard([&] {
            if (hadEnv)
                qputenv("CHITRA_VIDEOS_START_MUTED", oldEnv);
            else
                qunsetenv("CHITRA_VIDEOS_START_MUTED");
        });

        UiHarness ui;
        ui.configText = config;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString mp4Path = ui.dir.filePath("clip.mp4");
        {
            QProcess p;
            p.start(ffmpegBin, {"-y", "-loglevel", "error", "-f", "lavfi", "-i",
                                "color=c=0x1e88e5:s=160x120:r=15:d=30", "-c:v", "mpeg4", "-pix_fmt", "yuv420p",
                                "-movflags", "+faststart", mp4Path});
            QVERIFY(p.waitForFinished(15000) && p.exitCode() == 0);
        }
        QFile clip(mp4Path);
        QVERIFY(clip.open(QIODevice::ReadOnly));
        const QByteArray clipBytes = clip.readAll();
        QVERIFY(ui.init("videos-start-muted", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            if (!db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            QImage img(160, 120, QImage::Format_RGB32);
            img.fill(QColor("#2060c8"));
            QByteArray png;
            QBuffer buf(&png);
            buf.open(QIODevice::WriteOnly);
            img.save(&buf, "PNG");
            QVector<chitra::LightAsset> assets;
            const struct { const char *id; qint64 ts; quint8 flags; } rows[] = {
                {"vid", 1796800002000LL, chitra::FlagVideo}, {"live", 1796800001000LL, chitra::FlagLivePhoto}};
            for (const auto &row : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = row.id;
                a.filename = QString("%1.MOV").arg(row.id);
                a.captureEpochMs = row.ts;
                a.localDay = 20261209;
                a.width = 160;
                a.height = 120;
                a.flags = row.flags;
                a.thumbChecksum = QString("th_") + row.id;
                assets.push_back(a);
                if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png).isEmpty()
                    || cache.storeBytes(a.compositeKey(), chitra::CacheTier::Display, "png", png).isEmpty()
                    || cache.storeBytes(a.compositeKey(), chitra::CacheTier::Video, "mp4", clipBytes).isEmpty())
                    return false;
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 'live';",
                                        nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        }));

        const auto audioMuted = [&]() -> int {
            auto *view = named(ui.root, "videoPlayerView");
            auto *audio = view ? view->findChild<QObject *>("videoAudioOutput") : nullptr;
            return audio ? int(audio->property("muted").toBool()) : -1;
        };
        const auto openAndPlay = [&](const QString &key, const QString &id) {
            QTRY_VERIFY(ui.visibleTile(key) != nullptr);
            doubleClick(ui.window, ui.visibleTile(key));
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), id);
            if (id == "live") {
                QTRY_VERIFY(named(ui.root, "viewerLiveButton") != nullptr);
                click(ui.window, named(ui.root, "viewerLiveButton"));
            }
            QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "videoPlayerView") != nullptr, 5000);
        };
        const auto close = [&] {
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!ui.backend->viewerOpen());
        };

        QCOMPARE(ui.backend->videosStartMuted(), startsMuted);
        openAndPlay("icloud|vid", "vid");
        QTRY_COMPARE(audioMuted(), int(startsMuted));
        close();
        openAndPlay("icloud|live", "live");
        QTRY_COMPARE(audioMuted(), int(startsMuted));
        close();

        const bool locked = !env.isEmpty();
        if (locked)
            return; // the environment decides; the sheet can't change it
        // Changed live: the next video follows the setting.
        ui.backend->setSetting("viewer.videos_start_muted", !startsMuted);
        openAndPlay("icloud|vid", "vid");
        QTRY_COMPARE(audioMuted(), int(!startsMuted));
        // Changing the setting while a clip plays leaves that clip alone.
        ui.backend->setSetting("viewer.videos_start_muted", startsMuted);
        QTest::qWait(100);
        QCOMPARE(audioMuted(), int(!startsMuted));
        ui.backend->setSetting("viewer.videos_start_muted", !startsMuted);
        // Signals that fire while a clip plays (download progress, copying it) don't re-sample.
        ui.backend->setSetting("viewer.videos_start_muted", startsMuted);
        emit ui.backend->viewerMediaChanged();
        emit ui.backend->viewerChanged();
        QTest::qWait(100);
        QCOMPARE(audioMuted(), int(!startsMuted));
        ui.backend->setSetting("viewer.videos_start_muted", !startsMuted);
        // The viewer's choice wins over the setting, and carries to the next video.
        pressChar(ui.window, 'M');
        QTRY_COMPARE(audioMuted(), int(startsMuted));
        close();
        openAndPlay("icloud|live", "live");
        QTRY_COMPARE(audioMuted(), int(startsMuted));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #10: wheel zooms at the cursor, keys and double-click fit/100%, zoomed drag pans
    // without drag-out, arrows pan, and a settled zoom decodes the fixture's real pixels.
    // Info drawer (F1.4): I opens it beside the grid (right of the timeline rail), it follows
    // focus, stays open into the viewer, the viewer header shows where and when, and a held I peeks.
    void infoDrawerBesideGridAndViewer_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        if (qEnvironmentVariable("CHITRA_QA_MATRIX") == "full") {
            QTest::newRow("light-en") << QString("en") << true;
            QTest::newRow("dark-da") << QString("da") << false;
            QTest::newRow("light-ar-rtl") << QString("ar") << true;
        }
    }

    void infoDrawerBesideGridAndViewer() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QStringLiteral("info-drawer-%1").arg(QTest::currentDataTag()), language, light,
                        seedInfoCatalog));
        chitra::InfoPanel *info = ui.backend->info();
        info->setPeekHoldMs(60 * 60 * 1000); // key clicks below are taps, however slow the machine

        // The drawer is built only while shown: nothing at startup.
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QVERIFY(!named(ui.root, "infoPanel"));
        auto *first = ui.visibleTile("icloud|info-0");
        QVERIFY(first);
        click(ui.window, first);
        QTRY_COMPARE(ui.backend->focusedIndex(), 0);
        const qreal gridWidth = gridArea->width();

        QTest::keyClick(ui.window, Qt::Key_I);
        QTRY_VERIFY(named(ui.root, "infoPanel"));
        auto *drawer = named(ui.root, "infoPanel");
        QTRY_VERIFY(drawer->isVisible() && drawer->width() > 200);
        QTRY_VERIFY(gridArea->width() < gridWidth - 200); // the grid shrinks; nothing is covered
        const QRectF drawerRect = drawer->mapRectToScene(QRectF(0, 0, drawer->width(), drawer->height()));
        const QRectF gridRect = gridArea->mapRectToScene(QRectF(0, 0, gridArea->width(), gridArea->height()));
        // On the grid's far side from the sidebar (left of it in RTL), never over it or its rail.
        const bool rtl = QGuiApplication::layoutDirection() == Qt::RightToLeft;
        QVERIFY2(rtl ? drawerRect.right() <= gridRect.left() + 1 : drawerRect.left() >= gridRect.right() - 1,
                 "drawer overlaps the grid or its timeline rail");
        auto *title = named(drawer, "infoTitle");
        QVERIFY(title);
        QTRY_COMPARE(title->property("text").toString(), QString("Lisbon"));
        auto *camera = named(drawer, "infoCamera");
        QTRY_VERIFY(camera && camera->isVisible());
        QVERIFY(named(drawer, "infoMap")->isVisible());
        QCOMPARE(named(drawer, "infoFilename")->property("text").toString(), QString("IMG_4821.HEIC"));
        QVERIFY(ui.snapshot("grid"));

        // Focus moves, the drawer follows; a photo without camera tags hides that section.
        QTest::keyClick(ui.window, Qt::Key_Right);
        QTRY_COMPARE(named(drawer, "infoFilename")->property("text").toString(), QString("IMG_4822.HEIC"));
        QTRY_VERIFY(!camera->isVisible());
        QVERIFY(!named(drawer, "infoMap")->isVisible());

        // Into the viewer: the drawer stays, the header says where and when.
        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QVERIFY(drawer->isVisible());
        QTest::keyClick(ui.window, Qt::Key_Left);
        QTRY_COMPARE(ui.backend->viewerIndex(), 0);
        auto *viewerTitle = named(ui.root, "viewerTitle");
        auto *viewerSubtitle = named(ui.root, "viewerSubtitle");
        QVERIFY(viewerTitle && viewerSubtitle);
        QTRY_COMPARE(viewerTitle->property("text").toString(), QString("Lisbon"));
        const QString taken = QLocale().toString(QTime(10, 42), QLocale::ShortFormat);
        QVERIFY2(viewerSubtitle->property("text").toString().endsWith(taken),
                 qPrintable(viewerSubtitle->property("text").toString()));
        auto *when = named(drawer, "infoWhen");
        QVERIFY(when);
        const QString whenText = when->property("text").toString();
        QVERIFY2(whenText.contains(taken + QString::fromUtf8(" GMT\u22128")), qPrintable(whenText));
        QVERIFY(ui.snapshot("viewer"));

        // Tap I closes; a held I peeks (shown while down) and puts it back on release.
        QTest::keyClick(ui.window, Qt::Key_I);
        QTRY_VERIFY(!named(ui.root, "infoPanel"));
        QVERIFY(viewerTitle->property("text").toString() == QStringLiteral("Lisbon")); // header needs no drawer
        info->setPeekHoldMs(0);
        QTest::keyPress(ui.window, Qt::Key_I);
        QTRY_VERIFY(named(ui.root, "infoPanel") && named(ui.root, "infoPanel")->isVisible());
        QTest::keyRelease(ui.window, Qt::Key_I);
        QTRY_VERIFY(!named(ui.root, "infoPanel"));
        QVERIFY(!info->isOpen());
    }

    // Browser-style history: from a photo's info to Places and back (Alt+←, the mouse's side
    // buttons, the chip on the map), and Esc leaving the viewer as a step Forward can undo.
    void backForwardReturnsFromPlacesToThePhoto_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        if (qEnvironmentVariable("CHITRA_QA_MATRIX") == "full") {
            QTest::newRow("light-da") << QString("da") << true;
            QTest::newRow("dark-ar-rtl") << QString("ar") << false;
        }
    }

    void backForwardReturnsFromPlacesToThePhoto() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QStringLiteral("nav-history-%1").arg(QTest::currentDataTag()), language, light,
                        seedInfoCatalog));
        ui.backend->info()->setPeekHoldMs(60 * 60 * 1000); // I below is a tap, however slow the machine
        const auto viewerKey = [&] { return ui.backend->viewerAsset().value("compositeKey").toString(); };
        const auto clickMouseButton = [&](Qt::MouseButton button) {
            const QPoint centre(ui.window->width() / 2, ui.window->height() / 2);
            QTest::mouseMove(ui.window, centre);
            QTest::mouseClick(ui.window, button, Qt::NoModifier, centre);
        };

        // Open the second photo and step to the geotagged first one.
        click(ui.window, ui.visibleTile("icloud|info-1"));
        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTest::keyClick(ui.window, Qt::Key_Left);
        QTRY_COMPARE(viewerKey(), QString("icloud|info-0"));
        auto *viewerBack = named(ui.root, "viewerBackButton");
        QVERIFY(viewerBack);
        QCOMPARE(viewerBack->property("text").toString(),
                 QCoreApplication::translate("Main", "Back to All Photos"));

        // Its map in the info drawer goes to Places, which offers the way back to the photo.
        QTest::keyClick(ui.window, Qt::Key_I);
        QTRY_VERIFY(named(ui.root, "infoMap") && named(ui.root, "infoMap")->isVisible());
        click(ui.window, named(ui.root, "infoMap"));
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QVERIFY(!ui.backend->viewerOpen());
        QQuickItem *chip = nullptr;
        QTRY_VERIFY((chip = named(ui.root, "mapBackChip")) && chip->isVisible());
        QCOMPARE(chip->property("text").toString(),
                 QCoreApplication::translate("Main", "Back to photo"));
        // Starts the top bar, before the heading: on the left, or the right in right-to-left.
        auto *heading = named(ui.root, "mapHeading");
        waitForPlaced(ui.window, chip); // only just visible: the row may not have made room yet
        waitForPlaced(ui.window, heading);
        const QRectF chipRect = chip->mapRectToScene(QRectF(0, 0, chip->width(), chip->height()));
        const QRectF headingRect = heading->mapRectToScene(QRectF(0, 0, heading->width(), heading->height()));
        const bool rtl = QGuiApplication::layoutDirection() == Qt::RightToLeft;
        QVERIFY(rtl ? chipRect.left() >= headingRect.right() : chipRect.right() <= headingRect.left());
        QTRY_COMPARE(named(chip, "mapBackChipThumb")->property("status").toInt(), 1); // Image.Ready: the photo it goes back to
        QVERIFY(ui.snapshot("places-back-chip"));

        // Alt+← returns to the photo; the mouse's forward button goes to Places again.
        QTest::keyClick(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(viewerKey(), QString("icloud|info-0"));
        clickMouseButton(Qt::ForwardButton);
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QTRY_VERIFY((chip = named(ui.root, "mapBackChip")) && chip->isVisible());

        // The chip goes back too.
        waitForPlaced(ui.window, chip); // only just visible again, as above
        click(ui.window, chip);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(viewerKey(), QString("icloud|info-0"));

        // Esc leaves the viewer, as a step back: the grid on that photo, and Forward reopens it.
        QTest::keyClick(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|info-0"));
        QVERIFY(ui.backend->canGoForward());
        QTest::keyClick(ui.window, Qt::Key_Right, Qt::AltModifier);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(viewerKey(), QString("icloud|info-0"));
        clickMouseButton(Qt::BackButton);
        QTRY_VERIFY(!ui.backend->viewerOpen());
    }

    // Leaving the grid deep in the library and coming back lands where you were: P twice, and
    // Back past a timeline jump.
    void backForwardRestoresTheGridPosition() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("nav-grid", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        chitra::PhotoRowModel *model = ui.backend->rowModel();
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);

        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_VERIFY(!grid->property("moving").toBool());
        click(ui.window, ui.visibleTile("icloud|2019-03-2"));
        QCOMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-2"));
        // The row at the top of the grid (contentY isn't comparable across a model reset).
        const auto topRow = [&] {
            int row = -1;
            QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row), Q_ARG(qreal, 16),
                                      Q_ARG(qreal, grid->property("contentY").toReal() + 8));
            return row;
        };
        const int marchRow = topRow();
        QVERIFY(marchRow > 0);

        // P opens Places; P again goes back to March 2019, not to the top.
        pressChar(ui.window, 'P');
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        pressChar(ui.window, 'P');
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_COMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-2"));
        QTRY_VERIFY2(qAbs(topRow() - marchRow) <= 1,
                     qPrintable(QStringLiteral("top row %1, was %2").arg(topRow()).arg(marchRow)));
        QVERIFY(ui.backend->canGoForward()); // P went back rather than adding a step
        QVERIFY(ui.snapshot("back-to-march-2019"));

        // Back past the timeline jump: the top of the library. Forward: March 2019 again.
        QTest::keyClick(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_VERIFY(grid->property("atYBeginning").toBool());
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTest::keyClick(ui.window, Qt::Key_Right, Qt::AltModifier);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Switching photos swaps the drawer in one step: the map never collapses or blanks on the way.
    void infoDrawerSwitchesPhotosWithoutFlicker() {
        UiHarness ui;
        QVERIFY(ui.init("info-switch", "en", false, [](const QString &dataDir, const QString &rootDir) {
            if (!seedInfoCatalog(dataDir, rootDir))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            return db.open() && db.setAssetLocation("icloud", "info-2", 35.6762, 139.6503);
        }));
        auto *first = ui.visibleTile("icloud|info-0");
        QVERIFY(first);
        click(ui.window, first);
        ui.backend->info()->toggle();
        QTRY_VERIFY(named(ui.root, "infoPanel"));
        auto *drawer = named(ui.root, "infoPanel");
        auto *title = named(drawer, "infoTitle");
        auto *map = named(drawer, "infoMap");
        QVERIFY(title && map);
        QTRY_COMPARE(title->property("text").toString(), QString("Lisbon"));
        QTRY_VERIFY(map->isVisible() && map->width() > 200);

        // Share of the map that is bare placeholder, i.e. has no tile drawn over it.
        const QColor placeholder(ui.theme->colors().value("selection").toString());
        const auto blankShare = [&] {
            const QImage frame = grabScene(ui.window);
            const QRectF r = map->mapRectToScene(QRectF(0, 0, map->width(), map->height()));
            int blank = 0, total = 0;
            for (qreal x = r.left() + 8; x < r.right() - 8; x += 12) {
                for (qreal y = r.top() + 8; y < r.bottom() - 8; y += 12) {
                    const QColor c = frame.pixelColor((QPointF(x, y) * frame.devicePixelRatio()).toPoint());
                    blank += c == placeholder ? 1 : 0;
                    ++total;
                }
            }
            return double(blank) / total;
        };
        QTRY_VERIFY(blankShare() < 0.5);
        const QImage lisbon = cropScene(grabScene(ui.window), map->mapRectToScene(map->boundingRect()).toRect());

        // Two photos away, so its details were not read ahead.
        QVERIFY(!ui.backend->info()->isCached("icloud|info-2"));
        auto *third = ui.visibleTile("icloud|info-2");
        QVERIFY(third);
        QSignalSpy mapVisibility(map, &QQuickItem::visibleChanged);
        click(ui.window, third);
        QElapsedTimer timer;
        timer.start();
        bool arrived = false;
        while (!arrived && timer.elapsed() < 5000) {
            QVERIFY2(mapVisibility.isEmpty(), "the map collapsed between two photos that both have a location");
            QVERIFY2(blankShare() < 0.5, "the map went blank between two photos");
            const QImage now = cropScene(grabScene(ui.window), map->mapRectToScene(map->boundingRect()).toRect());
            arrived = title->property("text").toString() != QStringLiteral("Lisbon") && now != lisbon;
            QCoreApplication::processEvents();
        }
        QVERIFY(arrived);
        QCOMPARE(named(drawer, "infoFilename")->property("text").toString(), QString("IMG_4823.HEIC"));
        QCOMPARE(title->property("text").toString(), QString("Tokyo"));
        QVERIFY(ui.snapshot("switched"));
    }

    // F1.2: the next photo is read ahead under the very key the viewer's Image asks for,
    // so it comes from memory: its file on disk turned black after it was read ahead, and
    // the step still shows its own color.
    void viewerStepsOntoNeighboursReadAhead() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QList<QColor> colors = {QColor("#c02030"), QColor("#208050")};
        QString cacheRoot;
        QVERIFY(ui.init("viewer-read-ahead", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            cacheRoot = QDir(rootDir).filePath("cache");
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < colors.size(); ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("n%1").arg(i);
                a.filename = a.assetId + ".png";
                a.thumbChecksum = QString("thumb+/=%1").arg(i); // the URL's revision needs escaping
                a.localDay = 20240615;
                a.captureEpochMs = QDateTime(QDate(2024, 6, 15), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
                a.width = 400;
                a.height = 300;
                const QString png = QDir(rootDir).filePath(a.assetId + ".png");
                if (!saveSolidPng(png, colors.at(i), 400, 300))
                    return false;
                files.insert(a.assetId, png);
                assets.push_back(a);
            }
            return fixtures::seedAssets(db, "icloud", assets, files);
        }));
        auto *provider = static_cast<chitra::ThumbImageProvider *>(ui.engine.imageProvider("chitra"));
        QVERIFY(provider);
        QTRY_VERIFY(ui.visibleTile("icloud|n0"));
        doubleClick(ui.window, ui.visibleTile("icloud|n0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *zoom = named(ui.root, "viewerZoom");
        auto *img = named(ui.root, "viewerImage");
        QVERIFY(zoom && img);
        QTRY_VERIFY(img->property("showingCurrent").toBool());
        // n0 on screen and n1 read ahead, both at full size (and whatever the viewer
        // asked for before it was laid out).
        QTRY_VERIFY(provider->displayCacheBytes() >= qint64(2 * 400 * 300 * 4));
        QVERIFY(saveSolidPng(QDir(cacheRoot).filePath(chitra::CacheManager::shardedRelPath(
                                 chitra::CacheTier::Display, QStringLiteral("icloud|n1"), "png")),
                             Qt::black, 400, 300));
        const auto centreColor = [&] {
            const QPointF p = zoom->mapToScene(QPointF(zoom->width() / 2, zoom->height() / 2));
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((p * frame.devicePixelRatio()).toPoint());
        };
        QTest::keyClick(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("n1"));
        QTRY_VERIFY(img->property("showingCurrent").toBool());
        settle(ui.window);
        QCOMPARE(centreColor().rgb(), colors.at(1).rgb());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The drawer's map asks only for the tiles around the photo's real position: never a tile for a
    // position that is half old, half new while a switch updates the origin one axis at a time.
    void infoDrawerMapRequestsOnlyTilesAroundThePhoto() {
        UiHarness ui;
        QVERIFY(ui.init("info-map-tiles", "en", false, [](const QString &dataDir, const QString &rootDir) {
            if (!seedInfoCatalog(dataDir, rootDir))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            return db.open() && db.setAssetLocation("icloud", "info-2", 35.6762, 139.6503);
        }));
        ui.backend->detachMapTileProvider();
        ui.engine.removeImageProvider("maptile");
        auto *tiles = new RecordingMapTiles;
        ui.engine.addImageProvider("maptile", tiles);

        click(ui.window, ui.visibleTile("icloud|info-0"));
        ui.backend->info()->toggle();
        QTRY_VERIFY(named(ui.root, "infoPanel"));
        auto *drawer = named(ui.root, "infoPanel");
        auto *gps = named(drawer, "infoGps");
        auto *map = named(drawer, "infoMap");
        QVERIFY(gps && map);
        const auto gpsText = [&] { return gps->property("text").toString(); };
        QTRY_VERIFY(map->isVisible());
        const QString lisbonGps = gpsText();
        QTRY_VERIFY(map->isVisible() && map->width() > 200);

        // Where a spot sits on the zoom 11 world, relative to the map item's top left.
        const int n = 2048;
        const auto originOf = [&](double lat, double lon) {
            const double rad = lat * M_PI / 180;
            return QPointF((lon + 180) / 360 * n * 256 - map->width() / 2,
                           (1 - std::log(std::tan(rad) + 1 / std::cos(rad)) / M_PI) / 2 * n * 256 - map->height() / 2);
        };
        // The tiles the drawer draws for a spot: 3 x 2 around it, those in view.
        const auto expectedAround = [&](double lat, double lon) {
            const QPointF o = originOf(lat, lon);
            QSet<QString> ids;
            for (int i = 0; i < 6; ++i) {
                const int tx = int(std::floor(o.x() / 256)) + i % 3;
                const int ty = int(std::floor(o.y() / 256)) + i / 3;
                if (ty >= 0 && ty < n && tx * 256 - o.x() < map->width())
                    ids.insert(QStringLiteral("dark/11/%1/%2").arg(((tx % n) + n) % n).arg(ty));
            }
            return ids;
        };
        // The colour drawn a little off the photo's own spot, clear of the marker dot.
        const auto colorNear = [&](double lat, double lon) {
            const QPointF world = originOf(lat, lon) + QPointF(map->width() / 2 + 40, map->height() / 2 + 20);
            return RecordingMapTiles::colorOf(int(std::floor(world.x() / 256)) % n, int(std::floor(world.y() / 256)));
        };
        const auto drawnColor = [&] {
            const QImage frame = grabScene(ui.window);
            const QPointF at = map->mapToScene(QPointF(map->width() / 2 + 40, map->height() / 2 + 20));
            return frame.pixelColor((at * frame.devicePixelRatio()).toPoint());
        };
        const QSet<QString> lisbon = expectedAround(38.7139, -9.1334);
        const QSet<QString> tokyo = expectedAround(35.6762, 139.6503);
        QCOMPARE(lisbon.size(), 4);
        QCOMPARE(tokyo.size(), 4);
        const auto requestedSet = [&] {
            const QStringList all = tiles->requests();
            return QSet<QString>(all.begin(), all.end());
        };
        // Every tile image has finished loading, so every request this switch makes has been made.
        const std::function<int(QQuickItem *)> loadingTiles = [&](QQuickItem *item) {
            int loading = 0;
            for (auto *child : item->childItems()) {
                if (child->inherits("QQuickImage") && child->property("status").toInt() == 2) // Image.Loading
                    ++loading;
                loading += loadingTiles(child);
            }
            return loading;
        };
        const auto tilesLoaded = [&] {
            return loadingTiles(map) == 0 && !tiles->requests().isEmpty();
        };

        // Opening the map requests the 4 tiles around Lisbon, each once.
        QTRY_VERIFY(tilesLoaded());
        QCOMPARE(requestedSet(), lisbon);
        QCOMPARE(tiles->requests().size(), lisbon.size());
        QTRY_COMPARE(drawnColor(), colorNear(38.7139, -9.1334));

        // One switch to Tokyo: exactly the 4 tiles around Tokyo, none for a half-moved position.
        tiles->clear();
        click(ui.window, ui.visibleTile("icloud|info-2"));
        QTRY_VERIFY(gpsText() != lisbonGps);
        QTRY_VERIFY(tilesLoaded());
        QCOMPARE(requestedSet(), tokyo);
        QCOMPARE(tiles->requests().size(), tokyo.size());
        QTRY_COMPARE(drawnColor(), colorNear(35.6762, 139.6503));

        // Quick switches through a photo without a location and back: only ever tiles around a
        // real position, and the last map drawn is the right one.
        tiles->clear();
        click(ui.window, ui.visibleTile("icloud|info-1"));
        click(ui.window, ui.visibleTile("icloud|info-0"));
        click(ui.window, ui.visibleTile("icloud|info-2"));
        click(ui.window, ui.visibleTile("icloud|info-1"));
        QTRY_VERIFY(!map->isVisible());
        click(ui.window, ui.visibleTile("icloud|info-0"));
        QTRY_COMPARE(gpsText(), lisbonGps);
        QTRY_VERIFY(map->isVisible());
        QTRY_VERIFY(tilesLoaded());
        QTRY_COMPARE(drawnColor(), colorNear(38.7139, -9.1334));
        // The log is not cleared here: a request still being dispatched by the image-reader thread
        // for an earlier switch could land after a clear. Over the whole run, every request is for
        // a tile around Lisbon or Tokyo, and Lisbon's tiles were all asked for.
        const QSet<QString> allowed = QSet<QString>(lisbon).unite(tokyo);
        QVERIFY2(allowed.contains(requestedSet()),
                 qPrintable("unexpected tiles: " + QSet<QString>(requestedSet()).subtract(allowed).values().join(' ')));
        QVERIFY(requestedSet().contains(lisbon));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void viewerRefitsAfterContentSizeProbe_data() {
        QTest::addColumn<int>("catalogWidth");
        QTest::addColumn<int>("catalogHeight");
        QTest::newRow("larger-portrait") << 3000 << 4000;
        QTest::newRow("larger-landscape") << 5712 << 4284;
        QTest::newRow("smaller-landscape") << 96 << 72;
    }

    void viewerRefitsAfterContentSizeProbe() {
        QFETCH(int, catalogWidth);
        QFETCH(int, catalogHeight);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("viewer-refit-" + QString::fromLatin1(QTest::currentDataTag()), "en", false,
                        [&](const QString &dataDir, const QString &rootDir) {
            if (!seedZoomCatalog(dataDir, rootDir))
                return false;
            // An edited portrait derivative can differ in both size and orientation
            // from the catalog's original dimensions, discovered on the I/O worker.
            QImage portrait(600, 800, QImage::Format_RGB32);
            portrait.fill(QColor("#208050"));
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            // The downloaded files are the truth; the probe reads them, original first.
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            for (const chitra::CacheTier tier : {chitra::CacheTier::Display, chitra::CacheTier::Original}) {
                const QString cached = cache.lookupPath("icloud|other-0", tier, false);
                if (cached.isEmpty() || !portrait.save(cached, "PNG"))
                    return false;
            }
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const QByteArray sql = QString("UPDATE masters SET width = %1, height = %2 WHERE master_id = 'other-0'")
                                       .arg(catalogWidth).arg(catalogHeight).toUtf8();
            const int rc = sqlite3_exec(raw, sql.constData(), nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        }));
        QTRY_VERIFY(ui.visibleTile("icloud|zoom-0"));
        doubleClick(ui.window, ui.visibleTile("icloud|zoom-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *zoom = named(ui.root, "viewerZoom");
        auto *img = named(ui.root, "viewerImage");
        QVERIFY(zoom && img);
        QTRY_COMPARE(img->property("status").toInt(), 1);
        QTest::keyClick(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("other-0"));
        QTRY_COMPARE(ui.backend->viewerContentWidth(), 600);
        QTRY_COMPARE(ui.backend->viewerContentHeight(), 800);
        QTRY_COMPARE(img->property("status").toInt(), 1);
        QTRY_VERIFY2(std::abs(zoom->property("zoomScale").toReal()
                             - zoom->property("fitScale").toReal()) < 0.001,
                     qPrintable(QString("scale %1, fit %2").arg(zoom->property("zoomScale").toReal())
                                    .arg(zoom->property("fitScale").toReal())));
        // Assert actual fixture pixels near both ends of the fitted portrait.
        const auto verifyPixels = [&] {
            settle(ui.window);
            for (const qreal y : {12.0, 788.0}) {
                QTRY_VERIFY(([&] {
                    const qreal fit = std::min(zoom->width() / 600, zoom->height() / 800);
                    const qreal left = (zoom->width() - 600 * fit) / 2;
                    const qreal top = (zoom->height() - 800 * fit) / 2;
                    const QPointF p = zoom->mapToScene(QPointF(left + 300 * fit, top + y * fit));
                    const QImage frame = grabScene(ui.window);
                    // Offscreen grabs contain physical pixels but can carry a DPR tag of 1.
                    const QPoint pixel = (p * frame.devicePixelRatio()).toPoint();
                    return frame.rect().contains(pixel) && isGreenPixel(frame.pixelColor(pixel));
                })());
            }
        };
        verifyPixels();
        QVERIFY(ui.snapshot("portrait"));
        if (isOffscreenPlatform()) {
            ui.window->resize(760, 540);
            waitForPlaced(ui.window, zoom);
            verifyPixels();
        }
        QTest::keyClick(ui.window, Qt::Key_Left);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("zoom-0"));
        QTRY_COMPARE(img->property("status").toInt(), 1);
        QTRY_VERIFY(std::abs(zoom->property("zoomScale").toReal()
                            - zoom->property("fitScale").toReal()) < 0.001);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Zooming in fast at a corner and straight back out: the photo glides between notches,
    // never shows a gap past an edge it overflows, never leaves the viewport, and drifts back
    // to centre in step with the scale instead of snapping there at fit.
    void viewerFastZoomStaysInBoundsAndGlidesHome() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("viewer-zoom-glide", "en", false, seedZoomCatalog));
        doubleClick(ui.window, ui.visibleTile("icloud|zoom-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *zoom = named(ui.root, "viewerZoom");
        QVERIFY(zoom);
        QTRY_COMPARE(named(ui.root, "viewerImage")->property("status").toInt(), 1);
        QTRY_COMPARE(ui.backend->viewerContentWidth(), 2400);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());

        const auto num = [&](const char *p) { return zoom->property(p).toReal(); };
        const qreal fit = num("fitScale");
        const qreal W = zoom->width();
        const qreal H = zoom->height();
        // Photo centre's distance from the viewport centre, per axis.
        const auto offset = [&] {
            const qreal s = num("zoomScale");
            return QPointF(num("originX") + 2400 * s / 2 - W / 2, num("originY") + 1600 * s / 2 - H / 2);
        };
        QStringList violations;
        bool zoomingOut = false;
        QPointF startOffset;
        qreal startScale = 0;
        const auto check = [&] {
            const qreal s = num("zoomScale");
            const qreal ox = num("originX");
            const qreal oy = num("originY");
            const qreal sw = 2400 * s;
            const qreal sh = 1600 * s;
            const qreal eps = 0.5;
            const bool xOk = sw > W ? (ox <= eps && ox >= W - sw - eps) : (ox >= -eps && ox <= W - sw + eps);
            const bool yOk = sh > H ? (oy <= eps && oy >= H - sh - eps) : (oy >= -eps && oy <= H - sh + eps);
            if (!xOk || !yOk)
                violations << QStringLiteral("out of bounds: scale %1 origin %2,%3").arg(s).arg(ox).arg(oy);
            if (zoomingOut && startScale > fit) {
                const qreal t = std::max(0.0, (s - fit) / (startScale - fit));
                const QPointF o = offset();
                if (std::abs(o.x()) > std::abs(startOffset.x()) * t + 1
                    || std::abs(o.y()) > std::abs(startOffset.y()) * t + 1)
                    violations << QStringLiteral("off centre: scale %1 offset %2,%3 allowed %4,%5")
                                      .arg(s).arg(o.x()).arg(o.y())
                                      .arg(std::abs(startOffset.x()) * t).arg(std::abs(startOffset.y()) * t);
            }
        };
        const auto frames = QObject::connect(ui.window, &QQuickWindow::afterAnimating, ui.window, check);
        const auto disconnect = qScopeGuard([&] { QObject::disconnect(frames); });

        // Near the photo's top-left corner, where an anchored zoom-out used to open gaps.
        const auto sceneFor = [&](qreal cx, qreal cy) {
            const qreal s = num("zoomScale");
            return zoom->mapToScene(QPointF(num("originX") + cx * s, num("originY") + cy * s)).toPoint();
        };
        const QPoint corner = sceneFor(120, 120);
        for (int i = 0; i < 4; ++i) {
            wheelAt(ui.window, corner, 120);
            check();
        }
        // Notches glide instead of jumping, and add up while in flight.
        QVERIFY(zoom->property("zoomAnimating").toBool());
        QVERIFY(num("zoomScale") < fit * std::pow(1.25, 4) * 0.999);
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        QVERIFY2(std::abs(num("zoomScale") - fit * std::pow(1.25, 4)) < 1e-3 * fit,
                 qPrintable(QStringLiteral("scale %1, fit %2").arg(num("zoomScale")).arg(fit)));
        check();

        // Flick straight back out.
        startScale = num("zoomScale");
        startOffset = offset();
        QVERIFY2(std::abs(startOffset.x()) > 5 || std::abs(startOffset.y()) > 5, "zoom stayed centred");
        zoomingOut = true;
        for (int i = 0; i < 6; ++i) {
            wheelAt(ui.window, corner, -120);
            check();
        }
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        check();
        QVERIFY(!zoom->property("userZoomed").toBool());
        QVERIFY(std::abs(num("zoomScale") - fit) < 1e-6);
        QVERIFY2(violations.isEmpty(), qPrintable(violations.mid(0, 5).join('\n')));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void viewerZoomsAtCursorAndPans() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("viewer-zoom", "en", false, seedZoomCatalog));
        int launches = 0;
        ui.backend->setDragLauncher([&](const QList<QUrl> &, const QImage &) { ++launches; });

        auto *tile = ui.visibleTile("icloud|zoom-0");
        QVERIFY(tile);
        doubleClick(ui.window, tile);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("zoom.png"));
        auto *zoom = named(ui.root, "viewerZoom");
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(zoom && viewerImg);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        QTRY_VERIFY(zoom->width() > 200 && zoom->height() > 200);
        QTRY_COMPARE(ui.backend->viewerContentWidth(), 2400);
        QTRY_COMPARE(ui.backend->viewerContentHeight(), 1600);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());

        const auto sceneFor = [&](qreal cx, qreal cy) {
            const qreal s = zoom->property("zoomScale").toReal();
            const qreal ox = zoom->property("originX").toReal();
            const qreal oy = zoom->property("originY").toReal();
            return zoom->mapToScene(QPointF(ox + cx * s, oy + cy * s)).toPoint();
        };
        // Unrounded: whole scene points are a whole texel off the centre once a texel is ~1 DIP.
        const auto exactSceneFor = [&](qreal cx, qreal cy) {
            const qreal s = zoom->property("zoomScale").toReal();
            return zoom->mapToScene(QPointF(zoom->property("originX").toReal() + cx * s,
                                            zoom->property("originY").toReal() + cy * s));
        };
        const auto contentAt = [&](const QPoint &scene) {
            const QPointF local = zoom->mapFromScene(scene);
            const qreal s = zoom->property("zoomScale").toReal();
            const qreal ox = zoom->property("originX").toReal();
            const qreal oy = zoom->property("originY").toReal();
            return QPointF((local.x() - ox) / s, (local.y() - oy) / s);
        };
        const auto pixelAt = [&](const QPointF &scene) {
            ui.window->update();
            const QImage frame = grabScene(ui.window);
            // The pixel that contains the point; rounding can pick its neighbour, a whole pixel off.
            const QPointF at = scene * frame.devicePixelRatio();
            const QPoint px(qFloor(at.x()), qFloor(at.y()));
            return frame.rect().contains(px) ? frame.pixelColor(px) : QColor();
        };

        // Vertically centred, so keeping the photo's edges clamped never moves this point.
        const QPoint anchor = sceneFor(600, 800);
        const QPointF contentBefore = contentAt(anchor);
        const qreal scaleBefore = zoom->property("zoomScale").toReal();
        const QColor before = pixelAt(anchor);
        QVERIFY2(before.red() > 140 && before.green() < 80 && before.blue() < 80, qPrintable(before.name()));

        wheelAt(ui.window, anchor, 120);
        QTRY_VERIFY(zoom->property("zoomScale").toReal() > scaleBefore * 1.2);
        QVERIFY(zoom->property("userZoomed").toBool());
        const QPointF contentAfter = contentAt(anchor);
        QVERIFY2(std::abs(contentAfter.x() - contentBefore.x()) < 1.5
                     && std::abs(contentAfter.y() - contentBefore.y()) < 1.5,
                 qPrintable(QStringLiteral("%1,%2 vs %3,%4")
                                .arg(contentAfter.x()).arg(contentAfter.y())
                                .arg(contentBefore.x()).arg(contentBefore.y())));
        const QColor after = pixelAt(anchor);
        QVERIFY2(after.red() > 140 && after.green() < 80 && after.blue() < 80, qPrintable(after.name()));

        const qreal fit = zoom->property("fitScale").toReal();
        for (int i = 0; i < 8; ++i)
            wheelAt(ui.window, anchor, -240);
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        QVERIFY(zoom->property("zoomScale").toReal() >= fit * 0.99);
        QVERIFY(!zoom->property("userZoomed").toBool());

        // A real mouse notch on Wayland also carries a 15 px pixelDelta; it must still zoom a
        // full step, not the ~3% a touchpad's 15 px would.
        waylandWheel(ui.window, zoom, 1);
        QTRY_VERIFY(zoom->property("zoomScale").toReal() > fit * 1.2);
        for (int i = 0; i < 4; ++i)
            wheelAt(ui.window, anchor, -240);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool() && !zoom->property("zoomAnimating").toBool());

        // Wait for each glide to settle before sampling zoomScale: userZoomed turns true
        // as soon as zoomScale passes fitScale * 1.01, mid-animation (#346).
        pressChar(ui.window, '+');
        QTRY_VERIFY(zoom->property("userZoomed").toBool() && !zoom->property("zoomAnimating").toBool());
        const qreal plus = zoom->property("zoomScale").toReal();
        pressChar(ui.window, '-');
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        QVERIFY(zoom->property("zoomScale").toReal() < plus - 0.01);
        pressKey(ui.window, Qt::Key_1);
        const qreal one = zoom->property("oneToOne").toReal();
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool()
                    && std::abs(zoom->property("zoomScale").toReal() - one) < 0.05);
        pressKey(ui.window, Qt::Key_0);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool() && !zoom->property("zoomAnimating").toBool());
        QVERIFY(std::abs(zoom->property("zoomScale").toReal() - zoom->property("fitScale").toReal()) < 0.02);

        const QPoint dbl = sceneFor(300, 300);
        QTest::mouseDClick(ui.window, Qt::LeftButton, Qt::NoModifier, dbl);
        QTRY_VERIFY(zoom->property("userZoomed").toBool() && !zoom->property("zoomAnimating").toBool());
        QTest::mouseDClick(ui.window, Qt::LeftButton, Qt::NoModifier, dbl);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool() && !zoom->property("zoomAnimating").toBool());

        pressKey(ui.window, Qt::Key_1);
        QTRY_VERIFY(zoom->property("userZoomed").toBool());
        // userZoomed turns true when the glide starts; pan from the settled 1:1 view, not mid-glide.
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        const qreal ox = zoom->property("originX").toReal();
        const QPoint dragEnd = pressAndDrag(ui.window, zoom, QPoint(60, -30));
        QVERIFY(!ui.backend->dragOutPreparing());
        QCOMPARE(launches, 0);
        QVERIFY2(std::abs(zoom->property("originX").toReal() - ox) > 20,
                 qPrintable(QStringLiteral("originX %1 -> %2 userZoomed %3")
                                .arg(ox)
                                .arg(zoom->property("originX").toReal())
                                .arg(zoom->property("userZoomed").toBool())));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, dragEnd);
        QCOMPARE(launches, 0);

        const int index = ui.backend->viewerIndex();
        const qreal panned = zoom->property("originX").toReal();
        pressKey(ui.window, Qt::Key_Right);
        QCOMPARE(ui.backend->viewerIndex(), index);
        QVERIFY2(std::abs(zoom->property("originX").toReal() - panned) > 10,
                 qPrintable(QStringLiteral("originX %1 -> %2").arg(panned).arg(zoom->property("originX").toReal())));
        const qreal oy = zoom->property("originY").toReal();
        pressKey(ui.window, Qt::Key_J);
        QVERIFY2(std::abs(zoom->property("originY").toReal() - oy) > 10,
                 qPrintable(QStringLiteral("originY %1 -> %2").arg(oy).arg(zoom->property("originY").toReal())));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());
        QVERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("other.png"));
        QVERIFY(!zoom->property("userZoomed").toBool());
        // A photo smaller than the viewport: 1 is 100%, not the upscaled fit.
        pressKey(ui.window, Qt::Key_1);
        QTRY_VERIFY(std::abs(zoom->property("zoomScale").toReal() - zoom->property("oneToOne").toReal()) < 0.05);
        QVERIFY(zoom->property("zoomScale").toReal() < zoom->property("fitScale").toReal() * 0.5);
        QVERIFY(!zoom->property("userZoomed").toBool());
        pressKey(ui.window, Qt::Key_0);

        click(ui.window, named(ui.root, "viewerPrevButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("zoom.png"));
        const qreal oneToOne = zoom->property("oneToOne").toReal();
        QPoint checker = sceneFor(1000.5, 800.5);
        for (int i = 0; i < 14 && zoom->property("zoomScale").toReal() < oneToOne * 3.0; ++i) {
            wheelAt(ui.window, checker, 240);
            QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
            checker = sceneFor(1000.5, 800.5);
        }
        QVERIFY2(zoom->property("zoomScale").toReal() >= oneToOne * 2.5, "zoom did not reach the checker");
        auto *detailTimer = zoom->findChild<QObject *>("viewerDetailTimer");
        auto *detailA = named(ui.root, "viewerDetailA");
        auto *detailB = named(ui.root, "viewerDetailB");
        QVERIFY(detailTimer && detailA && detailB);
        const auto expectedDetailUrl = [&] {
            QVariant rect;
            QMetaObject::invokeMethod(zoom, "visibleRect", Q_RETURN_ARG(QVariant, rect),
                                      Q_ARG(QVariant, ui.backend->viewerContentWidth()),
                                      Q_ARG(QVariant, ui.backend->viewerContentHeight()));
            QVariant url;
            QMetaObject::invokeMethod(zoom, "regionUrl", Q_RETURN_ARG(QVariant, url),
                                      Q_ARG(QVariant, QStringLiteral("original")),
                                      Q_ARG(QVariant, rect));
            return QUrl(url.toString());
        };
        const QUrl zoomedUrl = expectedDetailUrl();
        QVERIFY(zoomedUrl.isValid());
        // Wait for the final zoomed region (and original tier) to finish loading with no
        // pending detailTimer or hidden-slot decode left over from an earlier wheel step (#346).
        QTRY_VERIFY_WITH_TIMEOUT(
            zoom->property("detailReady").toBool()
                && !detailTimer->property("running").toBool()
                && (zoom->property("detailSlot").toInt() == 0 ? detailA : detailB)->property("source").toUrl() == zoomedUrl
                && (zoom->property("detailSlot").toInt() == 0 ? detailA : detailB)->property("status").toInt() == 1
                && (zoom->property("detailSlot").toInt() == 0 ? detailB : detailA)->property("wanted").toString().isEmpty(),
            5000);
        {
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(rendered.wait(2000));
        }
        // The detail is filtered smoothly (nearest-neighbour turned a zoom into blocks), so a
        // one-pixel checker blends a little at a screen pixel off the texel centre. A detail
        // misplaced by a source pixel would swap dark and light outright.
        const QColor dark = pixelAt(exactSceneFor(1000.5, 800.5));
        const QColor light = pixelAt(exactSceneFor(1001.5, 800.5));
        QVERIFY2(dark.red() < 70 && light.red() > 170,
                 qPrintable(QStringLiteral("detail pixels %1 / %2").arg(dark.name(), light.name())));
        {
            // The decoded region sits on whole pixels of the file, which is what the provider
            // decodes; a fractional rect would be stretched over it and shift the detail.
            auto *detail = zoom->property("detailSlot").toInt() == 0 ? detailA : detailB;
            QVERIFY(detail);
            for (const char *p : {"cx", "cy", "cw", "ch"}) {
                const qreal v = detail->property(p).toReal();
                QVERIFY2(std::abs(v - std::round(v)) < 1e-6, qPrintable(QStringLiteral("%1 = %2").arg(p).arg(v)));
            }
        }
        QVERIFY(ui.snapshot("zoomed"));

        // A pan loads the new region in the hidden slot and then frees the one it replaces,
        // so only one screen-sized detail image stays decoded.
        const int slotBefore = zoom->property("detailSlot").toInt();
        pressKey(ui.window, Qt::Key_Right);
        const QUrl pannedUrl = expectedDetailUrl();
        QVERIFY(pannedUrl.isValid() && pannedUrl != zoomedUrl);
        auto *stale = slotBefore == 0 ? detailA : detailB;
        auto *shown = slotBefore == 0 ? detailB : detailA;
        QTRY_VERIFY_WITH_TIMEOUT(zoom->property("detailSlot").toInt() != slotBefore
                                     && zoom->property("detailReady").toBool()
                                     && !detailTimer->property("running").toBool()
                                     && shown->property("source").toUrl() == pannedUrl
                                     && shown->property("status").toInt() == 1,
                                 5000);
        QCOMPARE(stale->property("source").toUrl(), QUrl());
        QCOMPARE(shown->property("status").toInt(), 1);

        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());
        QVERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #177 / Q25: fast cached opens stay quiet; slow photos keep the center clear, preserve the
    // current item's preview fitted and centered, and show one compact bottom-trailing corner status.
    // F1.18: Shift+S plays the view fullscreen from the focused photo, in the grid's order, and
    // Esc puts the window, focus and grid back, on the last photo shown. Each photo appears
    // only once decoded, crossfading from the one before; a photo that can't load is
    // skipped; a video and a Live Photo show their still without playing; Left/Right step,
    // Space pauses, the end wraps round, and the window's other shortcuts wait. Time is the
    // test's: it fires the interval itself.
    void slideshowPlaysTheViewAndRestoresTheWindow() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("slideshow", "en", false, seedSlideshowCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 6);
        QTRY_VERIFY(ui.visibleTile("icloud|s1"));
        click(ui.window, ui.visibleTile("icloud|s1"));
        QTRY_COMPARE(ui.backend->focusedIndex(), 1);
        QPointer<QQuickItem> focusBefore = ui.window->activeFocusItem();
        QVERIFY(focusBefore);
        const QWindow::Visibility visibilityBefore = ui.window->visibility();
        QVERIFY(visibilityBefore != QWindow::FullScreen);
        const bool sidebarBefore = ui.window->property("sidebarOpen").toBool();
        QVERIFY(!slideshowPopup(ui.root)); // nothing loaded until asked

        auto centre = [&] {
            const QImage frame = ui.window->grabWindow();
            return frame.pixelColor(frame.width() / 2, frame.height() / 2);
        };
        auto shownKey = [&] { return slideshowPopup(ui.root)->property("shownKey").toString(); };
        auto settled = [&](const QString &key, const QColor &color) {
            QObject *show = slideshowPopup(ui.root);
            return show && show->property("shownKey").toString() == key && !show->property("fading").toBool()
                && ui.backend->viewerAsset().value("compositeKey").toString() == key && sameColor(centre(), color);
        };
        auto fireInterval = [&] {
            QObject *timer = slideshowPopup(ui.root)->property("timer").value<QObject *>();
            QVERIFY(timer);
            QVERIFY(QMetaObject::invokeMethod(timer, "triggered"));
        };

        pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_VERIFY(slideshowPopup(ui.root));
        QObject *show = slideshowPopup(ui.root);
        QVERIFY(ui.backend->slideshowRunning());
        QCOMPARE(ui.window->visibility(), QWindow::FullScreen);
        QCOMPARE(ui.window->property("sidebarOpen").toBool(), sidebarBefore); // S didn't fire too
        auto *content = show->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
        auto *accessible = QAccessible::queryAccessibleInterface(content);
        QVERIFY(accessible);
        QCOMPARE(accessible->text(QAccessible::Name), QString("Slideshow"));
        QVERIFY(!accessible->text(QAccessible::Description).isEmpty());
        QTRY_VERIFY2(settled("icloud|s1", kSlideGreen), qPrintable(centre().name()));
        // The viewer under it decodes nothing: the slideshow draws the photo.
        QCOMPARE(named(ui.root, "viewerImage")->property("source").toUrl(), QUrl());
        QVERIFY(ui.snapshot("green"));

        // The interval passes: s2 can't load, so the video s3's still crossfades in. Every
        // frame on the way is green, blue or a blend of the two.
        show->setProperty("fadeMs", 1500);
        fireInterval();
        int blends = 0;
        QElapsedTimer guard;
        guard.start();
        while (!settled("icloud|s3", kSlideBlue) && guard.elapsed() < 10000) {
            const QColor c = centre();
            QVERIFY2(isBlendOf(c, kSlideGreen, kSlideBlue), qPrintable(c.name()));
            if (!sameColor(c, kSlideGreen) && !sameColor(c, kSlideBlue))
                ++blends;
            QTest::qWait(16);
        }
        QVERIFY2(settled("icloud|s3", kSlideBlue), qPrintable(shownKey() + " " + centre().name()));
        QVERIFY(blends > 0);
        QCOMPARE(ui.backend->viewerIndex(), 3);
        QVERIFY(ui.backend->viewerMediaUrl().isEmpty());
        QVERIFY(!named(ui.root, "videoPlayerLoader")->property("item").value<QObject *>());

        // Right steps to the Live Photo s4, without playing its clip. It is portrait: beside it
        // the blue photo fades to black with the rest of it, rather than staying until the end.
        pressKey(ui.window, Qt::Key_Right);
        int sideBlends = 0;
        guard.restart();
        while (!settled("icloud|s4", kSlideAmber) && guard.elapsed() < 10000) {
            const QImage frame = ui.window->grabWindow();
            const QColor side = frame.pixelColor(frame.width() / 10, frame.height() / 2);
            QVERIFY2(isBlendOf(side, kSlideBlue, Qt::black), qPrintable(side.name()));
            if (!sameColor(side, kSlideBlue) && !sameColor(side, Qt::black))
                ++sideBlends;
            QTest::qWait(16);
        }
        QVERIFY2(settled("icloud|s4", kSlideAmber), qPrintable(shownKey() + " " + centre().name()));
        QVERIFY(sideBlends > 0);
        // The software renderer draws a fading layer's empty areas dark anyway, so it can't
        // tell whether each photo has its matte; check that directly.
        for (const char *name : {"slideshowLayerA", "slideshowLayerB"})
            QCOMPARE(named(ui.root, name)->property("color").value<QColor>(), QColor(Qt::black));
        {
            const QImage frame = ui.window->grabWindow();
            QVERIFY(sameColor(frame.pixelColor(frame.width() / 10, frame.height() / 2), Qt::black));
        }
        show->setProperty("fadeMs", 0);
        QVERIFY(ui.backend->viewerMediaUrl().isEmpty());
        QVERIFY(!ui.backend->viewerLivePlaying());
        pressKey(ui.window, Qt::Key_Left);
        QTRY_VERIFY2(settled("icloud|s3", kSlideBlue), qPrintable(centre().name()));
        pressKey(ui.window, Qt::Key_Left); // skips s2 on the way back too
        QTRY_VERIFY2(settled("icloud|s1", kSlideGreen), qPrintable(centre().name()));
        pressKey(ui.window, Qt::Key_Right);
        QTRY_VERIFY2(settled("icloud|s3", kSlideBlue), qPrintable(centre().name()));

        // Space pauses and resumes the interval.
        auto *timer = show->property("timer").value<QObject *>();
        QVERIFY(timer->property("running").toBool());
        pressKey(ui.window, Qt::Key_Space);
        QVERIFY(show->property("paused").toBool());
        QVERIFY(!timer->property("running").toBool());
        auto *pausedPill = named(content, "slideshowPaused");
        QVERIFY(pausedPill && pausedPill->isVisible());
        pressKey(ui.window, Qt::Key_Space);
        QVERIFY(!show->property("paused").toBool());
        QVERIFY(timer->property("running").toBool());

        // The window's own shortcuts wait while it runs, the grid's jumps, selection and
        // Go to Date included.
        const int viewerBefore = ui.backend->viewerIndex();
        pressKey(ui.window, Qt::Key_S);
        pressKey(ui.window, Qt::Key_I);
        pressKey(ui.window, Qt::Key_G);
        pressKey(ui.window, Qt::Key_G);
        pressKey(ui.window, Qt::Key_G, Qt::ShiftModifier);
        pressKey(ui.window, Qt::Key_BracketLeft);
        pressKey(ui.window, Qt::Key_BracketRight);
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QCOMPARE(ui.window->property("sidebarOpen").toBool(), sidebarBefore);
        QVERIFY(ui.backend->slideshowRunning());
        QCOMPARE(shownKey(), QString("icloud|s3"));
        QCOMPARE(ui.backend->viewerIndex(), viewerBefore);
        QCOMPARE(ui.backend->focusedIndex(), viewerBefore);
        QCOMPARE(ui.backend->selectedCount(), 0);
        QVERIFY(!ui.window->property("goToDateSheet").value<QObject *>()
                || !ui.window->property("goToDateSheet").value<QObject *>()->property("visible").toBool());

        // On to the end, and round to the start.
        fireInterval();
        QTRY_VERIFY2(settled("icloud|s4", kSlideAmber), qPrintable(centre().name()));
        fireInterval();
        QTRY_VERIFY2(settled("icloud|s5", kSlidePurple), qPrintable(centre().name()));
        fireInterval();
        QTRY_VERIFY2(settled("icloud|s0", kSlideRed), qPrintable(centre().name()));

        // Esc: the window as it was, focus back, and the grid on the last photo shown.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!slideshowPopup(ui.root));
        QVERIFY(!ui.backend->slideshowRunning());
        QVERIFY(!ui.backend->viewerOpen());
        QCOMPARE(ui.window->visibility(), visibilityBefore);
        QCOMPARE(ui.backend->focusedIndex(), 0);
        QTRY_COMPARE(ui.window->activeFocusItem(), focusBefore.data());
        ui.verifyTileRenderedColor("icloud|s0", isRedPixel, "red s0 tile");
        // Nobody picked the last slide, so Ctrl+click doesn't take it along (#671).
        click(ui.window, ui.visibleTile("icloud|s1"), Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 1);
        QVERIFY(ui.backend->isSelected(1));
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->selectedCount(), 0);
        ui.backend->setFocusedIndex(0);
        // The grid's keys work again.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->focusedIndex(), 1);

        // Years and Months show summaries, not the photos a slideshow would play: it stays off.
        for (const auto &[key, granularity] : {std::pair{Qt::Key_1, "years"}, std::pair{Qt::Key_2, "months"}}) {
            pressKey(ui.window, key);
            QTRY_COMPARE(ui.backend->gridGranularity(), QString(granularity));
            pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
            QTest::qWait(50);
            QVERIFY(!ui.backend->slideshowRunning());
        }
        pressKey(ui.window, Qt::Key_3);
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_VERIFY(ui.backend->slideshowRunning());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->slideshowRunning());
    }

    // F1.18: a slideshow where nothing can be shown ends at once and says why, rather than
    // trying the same photos forever. Preferences offers its interval.
    void slideshowOfNothingShowableEndsAndSaysWhy() {
        UiHarness ui;
        QVERIFY(ui.init("slideshow-empty", "en", false, [](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0})
                || !writeSlideshowConfig(rootDir))
                return false;
            const QString broken = QDir(rootDir).filePath("broken.png");
            // Two photos whose display image is corrupt, one not downloaded while offline.
            return writeFile(broken, "not an image")
                && fixtures::seedAssets(db, "icloud", {slideshowAsset(0), slideshowAsset(1), slideshowAsset(2)},
                                        {{"s0", broken}, {"s1", broken}});
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        const QWindow::Visibility visibilityBefore = ui.window->visibility();
        pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_VERIFY(!ui.backend->slideshowRunning());
        QTRY_VERIFY(!slideshowPopup(ui.root));
        QVERIFY(!ui.backend->viewerOpen());
        QCOMPARE(ui.backend->noticeMessage(), QString("None of these photos can be shown right now."));
        QCOMPARE(ui.window->visibility(), visibilityBefore);

        const QVariantList settings = ui.backend->settings();
        const auto interval = std::find_if(settings.cbegin(), settings.cend(), [](const QVariant &v) {
            return v.toMap().value("id").toString() == "slideshow.interval_s";
        });
        QVERIFY(interval != settings.cend());
        QCOMPARE(interval->toMap().value("value").toDouble(), 600.0);
        QCOMPARE(ui.backend->slideshowIntervalMs(), 600000);
    }

    // F1.18 (#325 review): when every other photo fails, the one on screen stays, and the
    // slideshow looks again each interval, so a photo that becomes readable is shown.
    void slideshowFindsAPhotoThatComesBack() {
        UiHarness ui;
        QString broken;
        QVERIFY(ui.init("slideshow-retry", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0})
                || !writeSlideshowConfig(rootDir))
                return false;
            const QString red = QDir(rootDir).filePath("red.png");
            const QString source = QDir(rootDir).filePath("s1.png");
            broken = QDir(rootDir).filePath("cache/" + chitra::CacheManager::shardedRelPath(
                                                 chitra::CacheTier::Display, "icloud|s1", "png"));
            return writeFile(red, solidPngBytes(kSlideRed)) && writeFile(source, "not an image")
                && fixtures::seedAssets(db, "icloud", {slideshowAsset(0), slideshowAsset(1)},
                                        {{"s0", red}, {"s1", source}});
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        ui.backend->setFocusedIndex(0);
        auto centre = [&] {
            const QImage frame = ui.window->grabWindow();
            return frame.pixelColor(frame.width() / 2, frame.height() / 2);
        };
        pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_VERIFY(slideshowPopup(ui.root));
        QObject *show = slideshowPopup(ui.root);
        QTRY_VERIFY2(show->property("shownKey").toString() == "icloud|s0" && sameColor(centre(), kSlideRed),
                     qPrintable(centre().name()));
        // s1 failed: s0 stays, and nothing is loading.
        QTRY_VERIFY(!show->property("fading").toBool() && show->property("candidateIndex").toInt() == -1);
        QVERIFY(ui.backend->slideshowRunning());
        auto *timer = show->property("timer").value<QObject *>();
        QVERIFY(timer->property("running").toBool());

        QVERIFY(QFile::exists(broken));
        QVERIFY(writeFile(broken, solidPngBytes(kSlideGreen))); // its display image is repaired
        QVERIFY(QMetaObject::invokeMethod(timer, "triggered"));
        QTRY_VERIFY2(show->property("shownKey").toString() == "icloud|s1" && !show->property("fading").toBool()
                         && sameColor(centre(), kSlideGreen),
                     qPrintable(centre().name()));
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|s1"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!slideshowPopup(ui.root));
    }

    // F1.18: the slideshow never shows a half-loaded photo. While the next one downloads, the
    // interval passing leaves the one on screen (no thumbnail, no blank); it moves on once the
    // download lands.
    void slideshowHoldsThePhotoUntilTheNextIsReady() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString gate = ui.dir.filePath("release-s1.flag");
        const QString asked = ui.dir.filePath("asked-s1.flag");
        const QString greenPath = ui.dir.filePath("green.png");
        QVERIFY(writeFile(greenPath, solidPngBytes(kSlideGreen)));
        const auto js = [](const QString &s) {
            return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
        };
        // Answers display requests for s1 only once the test creates the gate file.
        const QString mock = ui.dir.filePath("mock-held-display.py");
        QVERIFY(writeFile(mock, QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import json, pathlib, shutil, sys, threading, time\n"
            "cache_dir = pathlib.Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
            "gate, asked, green = pathlib.Path(%1), pathlib.Path(%2), pathlib.Path(%3)\n"
            "lock = threading.Lock()\n"
            "def emit(o):\n"
            "    with lock:\n"
            "        sys.stdout.write(json.dumps(o) + '\\n')\n"
            "        sys.stdout.flush()\n"
            "def deliver():\n"
            "    asked.touch()\n"
            "    for _ in range(1500):\n"
            "        if gate.exists():\n"
            "            break\n"
            "        time.sleep(0.02)\n"
            "    rel = 'display/00/00/s1.png'\n"
            "    (cache_dir / rel).parent.mkdir(parents=True, exist_ok=True)\n"
            "    part = cache_dir / f'copying-{threading.get_ident()}'\n"
            "    shutil.copyfile(green, part); part.replace(cache_dir / rel)  # whole, as the real one\n"
            "    emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': 's1', 'tier': 'display',\n"
            "          'cache_key': 'icloud|s1', 'rel_path': rel})\n"
            "for raw in sys.stdin:\n"
            "    msg = json.loads(raw.strip() or '{}')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'protocol': 6})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'sync_start':\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 3, 'total': 3})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'display' and 's1' in msg.get('asset_ids', []):\n"
            "        threading.Thread(target=deliver, daemon=True).start()\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n").arg(js(gate), js(asked), js(greenPath)).toUtf8()));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QVERIFY(ui.init("slideshow-hold", "en", false, [](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0})
                || !writeSlideshowConfig(rootDir))
                return false;
            const QString red = QDir(rootDir).filePath("red.png");
            const QString blue = QDir(rootDir).filePath("blue.png");
            // s1 isn't downloaded yet; its thumbnail is amber, so a frame showing it is caught.
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            return writeFile(red, solidPngBytes(kSlideRed)) && writeFile(blue, solidPngBytes(kSlideBlue))
                && fixtures::seedAssets(db, "icloud", {slideshowAsset(0), slideshowAsset(1), slideshowAsset(2)},
                                        {{"s0", red}, {"s2", blue}})
                && !cache.storeBytes("icloud|s1", chitra::CacheTier::Thumb, "png", solidPngBytes(kSlideAmber)).isEmpty();
        }, mock, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        ui.backend->setFocusedIndex(0);

        auto centre = [&] {
            const QImage frame = ui.window->grabWindow();
            return frame.pixelColor(frame.width() / 2, frame.height() / 2);
        };
        auto shown = [&] { return slideshowPopup(ui.root)->property("shownKey").toString(); };
        pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_VERIFY(slideshowPopup(ui.root));
        QTRY_VERIFY2(shown() == "icloud|s0" && sameColor(centre(), kSlideRed), qPrintable(centre().name()));
        QTRY_VERIFY(QFile::exists(asked)); // s1 is on its way

        QVERIFY(QMetaObject::invokeMethod(slideshowPopup(ui.root)->property("timer").value<QObject *>(), "triggered"));
        for (int frame = 0; frame < 10; ++frame) {
            QTest::qWait(20);
            QVERIFY2(sameColor(centre(), kSlideRed), qPrintable(centre().name()));
            QCOMPARE(shown(), QString("icloud|s0"));
            QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|s0"));
        }

        // Paused while s1 loads: it doesn't appear when it lands, only after the interval
        // that runs again on resuming.
        QObject *show = slideshowPopup(ui.root);
        pressKey(ui.window, Qt::Key_Space);
        QVERIFY(show->property("paused").toBool());
        QVERIFY(writeFile(gate, "go"));
        const auto s1Ready = [&] {
            for (const char *name : {"slideshowLayerA", "slideshowLayerB"}) {
                QQuickItem *layer = named(ui.root, name);
                if (layer && layer->property("assetKey").toString() == "icloud|s1"
                    && layer->property("status").toInt() == 1 /* Image.Ready */)
                    return true;
            }
            return false;
        };
        QTRY_VERIFY(s1Ready());
        for (int frame = 0; frame < 5; ++frame) {
            QTest::qWait(20);
            QVERIFY2(sameColor(centre(), kSlideRed), qPrintable(centre().name()));
            QCOMPARE(shown(), QString("icloud|s0"));
        }
        pressKey(ui.window, Qt::Key_Space);
        QVERIFY(!show->property("paused").toBool());
        QCOMPARE(shown(), QString("icloud|s0"));
        QVERIFY(QMetaObject::invokeMethod(show->property("timer").value<QObject *>(), "triggered"));
        QTRY_VERIFY2(shown() == "icloud|s1" && !slideshowPopup(ui.root)->property("fading").toBool()
                         && sameColor(centre(), kSlideGreen),
                     qPrintable(centre().name()));
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|s1"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!slideshowPopup(ui.root));
        QCOMPARE(ui.backend->focusedIndex(), 1);
    }

    void viewerCornerStatusQuietFastAndSlowPhotos() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });

        const QString gateWithPreview = ui.dir.filePath("release_preview_photo.flag");
        const QString gateNoPreview = ui.dir.filePath("release_nopreview_photo.flag");
        const QString mock = ui.dir.filePath("mock-slow-photo-sync.py");

        // Build PNG bytes for the mock sidecar to write on release:
        // slow-with-preview has catalog dims 200x150 (landscape) but actual display is 150x200 (portrait red).
        const QString redPortraitPath = ui.dir.filePath("red_portrait.png");
        const QString amberPath = ui.dir.filePath("amber_photo.png");
        QVERIFY(saveSolidPng(redPortraitPath, QColor("#d02040"), 150, 200));
        QVERIFY(saveSolidPng(amberPath, QColor("#c88a20"), 160, 120));

        const auto js = [](const QString &s) {
            return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
        };
        const QByteArray script = QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import json, os, pathlib, shutil, sys, threading, time\n"
            "cache_dir = pathlib.Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
            "gates = {'slow-prev': pathlib.Path(%1), 'slow-none': pathlib.Path(%2)}\n"
            "files = {'slow-prev': pathlib.Path(%3), 'slow-none': pathlib.Path(%4)}\n"
            "lock = threading.Lock()\n"
            "def emit(o):\n"
            "    with lock:\n"
            "        sys.stdout.write(json.dumps(o) + '\\n')\n"
            "        sys.stdout.flush()\n"
            "def deliver(aid, tier):\n"
            "    if tier != 'display' or aid not in gates:\n"
            "        return\n"
            "    gate = gates[aid]\n"
            "    for _ in range(400):\n"
            "        if gate.exists():\n"
            "            break\n"
            "        time.sleep(0.02)\n"
            "    if not gate.exists():\n"
            "        return\n"
            "    rel = f'display/00/00/{aid}.png'\n"
            "    dst = cache_dir / rel\n"
            "    dst.parent.mkdir(parents=True, exist_ok=True)\n"
            // Atomically, as the sidecar does: the viewer's read-ahead and its own request each
            // deliver the photo, and the second copy mustn't truncate a file being decoded.
            "    tmp = dst.with_name(f'{dst.name}.{threading.get_ident()}.tmp')\n"
            "    shutil.copyfile(files[aid], tmp)\n"
            "    os.replace(tmp, dst)\n"
            "    emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'display',\n"
            "          'cache_key': f'icloud|{aid}', 'rel_path': rel})\n"
            "for raw in sys.stdin:\n"
            "    raw = raw.strip()\n"
            "    if not raw: continue\n"
            "    msg = json.loads(raw)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'protocol': 6})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'sync_start':\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 3, 'total': 3})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        tier = msg.get('tier', 'thumb')\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            threading.Thread(target=deliver, args=(aid, tier), daemon=True).start()\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n").arg(js(gateWithPreview), js(gateNoPreview), js(redPortraitPath), js(amberPath)).toUtf8();
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QVERIFY(ui.init("corner-photos", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            auto solidBytes = [](const QColor &c, int w, int h) {
                QImage img(w, h, QImage::Format_RGB32);
                img.fill(c);
                QByteArray out;
                QBuffer buf(&out);
                buf.open(QIODevice::WriteOnly);
                img.save(&buf, "PNG");
                return out;
            };
            QVector<chitra::LightAsset> assets;
            auto make = [](const QString &id, const QString &name, qint64 ts, int w, int h) {
                chitra::LightAsset a;
                a.sourceId = "icloud"; a.assetId = id; a.filename = name;
                a.captureEpochMs = ts; a.localDay = 20261210; a.width = w; a.height = h;
                a.thumbChecksum = "th_" + id;
                return a;
            };
            assets << make("fast-cached", "FAST.PNG", 1796800003000LL, 200, 150);
            assets << make("slow-prev", "SLOW_PREV.PNG", 1796800002000LL, 200, 150);
            assets << make("slow-none", "SLOW_NONE.PNG", 1796800001000LL, 160, 120);
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            const QByteArray green = solidBytes(QColor("#208050"), 200, 150);
            const QByteArray blue = solidBytes(QColor("#2060c8"), 150, 200);
            return !cache.storeBytes("th_fast-cached", chitra::CacheTier::Thumb, "png", green).isEmpty()
                && !cache.storeBytes("icloud|fast-cached", chitra::CacheTier::Display, "png", green).isEmpty()
                && !cache.storeBytes("th_slow-prev", chitra::CacheTier::Thumb, "png", blue).isEmpty();
        }, mock, true));

        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|fast-cached"));

        auto *canvas = named(ui.root, "viewerCanvas");
        auto *zoom = named(ui.root, "viewerZoom");
        auto *viewerImg = named(ui.root, "viewerImage");
        auto *viewerThumb = named(ui.root, "viewerThumb");
        auto *pill = named(ui.root, "viewerMediaStatusPill");
        auto *label = named(ui.root, "viewerMediaStatusLabel");
        auto *spinner = named(ui.root, "viewerMediaSpinner");
        auto *retryBtn = named(ui.root, "viewerMediaRetryButton");
        auto *graceTimer = pill ? pill->findChild<QObject *>("viewerStatusGraceTimer") : nullptr;
        QVERIFY(canvas && zoom && viewerImg && viewerThumb && pill && label && spinner && retryBtn && graceTimer);

        // No legacy centered original status pill exists anywhere in the viewer.
        QVERIFY(!named(ui.root, "viewerOriginalStatus"));

        auto pixelAtScene = [&](const QPointF &pt) {
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((pt * frame.devicePixelRatio()).toPoint());
        };
        auto assertNoCenteredSpinner = [&] {
            const QRectF cRect = canvas->mapRectToScene(canvas->boundingRect());
            QQuickItem *centered = findItem(canvas, [&](QQuickItem *it) {
                if (!it->isVisible() || !QString::fromLatin1(it->metaObject()->className()).contains("BusyIndicator"))
                    return false;
                const QRectF r = it->mapRectToScene(it->boundingRect());
                return r.contains(cRect.center()) || std::abs(r.center().x() - cRect.center().x()) < 40;
            });
            QVERIFY2(!centered, "Found a centered BusyIndicator inside viewerCanvas");
        };

        // 1. Fast cached open stays quiet: green photo loads without showing any corner status. On a busy machine it can
        //    take longer than the grace period, when the status is right to show: here that doesn't end.
        const QVariant grace = graceTimer->property("interval");
        QVERIFY(graceTimer->setProperty("interval", 600000));
        int shownCount = 0;
        QObject::connect(pill, &QQuickItem::visibleChanged, pill, [&] {
            if (pill->isVisible())
                ++shownCount;
        });
        doubleClick(ui.window, ui.visibleTile("icloud|fast-cached"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("fast-cached"));
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        settle(ui.window);
        QCOMPARE(shownCount, 0);
        QVERIFY(!pill->isVisible());
        assertNoCenteredSpinner();
        const QPointF zoomCenter = zoom->mapToScene(QPointF(zoom->width() / 2, zoom->height() / 2));
        QTRY_VERIFY(isGreenPixel(pixelAtScene(zoomCenter)));

        QVERIFY(graceTimer->setProperty("interval", grace));

        // 2. Step to slow-prev (cached blue thumb, held red portrait display):
        //    blue preview renders fitted & centered, green pixels from fast-cached never leak,
        //    and after grace period a single compact bottom-trailing corner status appears.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("slow-prev"));
        QTRY_VERIFY(viewerThumb->isVisible());
        QTRY_VERIFY(isBluePixel(pixelAtScene(zoomCenter)));
        QVERIFY(!isGreenPixel(pixelAtScene(zoomCenter)));

        // Record fitted geometry before corner status appears.
        settle(ui.window);
        const qreal beforeScale = zoom->property("zoomScale").toReal();
        const qreal beforeOriginX = zoom->property("originX").toReal();
        const qreal beforeOriginY = zoom->property("originY").toReal();

        QTRY_VERIFY(pill->isVisible());
        settle(ui.window);
        assertNoCenteredSpinner();
        QVERIFY(spinner->isVisible() && spinner->property("running").toBool());
        QVERIFY(!retryBtn->isVisible());
        QCOMPARE(label->property("text").toString(), QString("Loading photo…"));

        // Verify bottom-trailing corner geometry (right/bottom in LTR) and clear center.
        const QRectF canvasRect = canvas->mapRectToScene(canvas->boundingRect());
        const QRectF pillRect = pill->mapRectToScene(pill->boundingRect());
        QVERIFY2(pillRect.left() > canvasRect.center().x(),
                 qPrintable(QString("pill not in trailing half: pill.left=%1 center.x=%2")
                                .arg(pillRect.left()).arg(canvasRect.center().x())));
        QVERIFY2(pillRect.top() > canvasRect.center().y(),
                 qPrintable(QString("pill not in bottom half: pill.top=%1 center.y=%2")
                                .arg(pillRect.top()).arg(canvasRect.center().y())));
        QVERIFY(canvasRect.contains(pillRect));
        QVERIFY(!pillRect.contains(canvasRect.center()));

        // Preview remains fitted, centered, and blue while corner status is visible.
        QCOMPARE(zoom->property("zoomScale").toReal(), beforeScale);
        QCOMPARE(zoom->property("originX").toReal(), beforeOriginX);
        QCOMPARE(zoom->property("originY").toReal(), beforeOriginY);
        QVERIFY(isBluePixel(pixelAtScene(zoomCenter)));
        QVERIFY(ui.snapshot("slow-photo-corner"));

        // Release display image: corner status clears, red portrait pixels replace blue preview,
        // and viewerZoom refits to the decoded 150x200 portrait dimensions.
        QVERIFY(writeFile(gateWithPreview, "go"));
        QTRY_COMPARE_WITH_TIMEOUT(viewerImg->property("status").toInt(), 1, 5000);
        QTRY_VERIFY(!pill->isVisible());
        QVERIFY(!spinner->property("running").toBool());
        QTRY_COMPARE(ui.backend->viewerContentWidth(), 150);
        QTRY_COMPARE(ui.backend->viewerContentHeight(), 200);
        QTRY_VERIFY(isRedPixel(pixelAtScene(zoomCenter)));

        // 3. Step to slow-none (no cached thumb, held amber display):
        //    previous red pixels must NOT leak; corner status appears and clears on delivery.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("slow-none"));
        settle(ui.window);
        QVERIFY(!isRedPixel(pixelAtScene(zoomCenter)));
        QTRY_VERIFY(pill->isVisible());
        QCOMPARE(label->property("text").toString(), QString("Loading photo…"));
        QVERIFY(writeFile(gateNoPreview, "go"));
        QTRY_COMPARE_WITH_TIMEOUT(viewerImg->property("status").toInt(), 1, 5000);
        QTRY_VERIFY(!pill->isVisible());
        QTRY_VERIFY(([&] {
            const QColor c = pixelAtScene(zoomCenter);
            return c.red() > 150 && c.green() > 100 && c.blue() < 80;
        })());

        // Closing viewer leaves zero timers/status over the grid.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY(!pill->isVisible());
        QVERIFY(!graceTimer->property("running").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #177 / Q25: video download (unknown & known MB progress), Live Photo clip load, and zoomed
    // full-resolution original requests all share the single quiet corner status clear of controls.
    void viewerCornerStatusVideoLiveAndOriginal() {
        const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
        QVERIFY2(!ffmpegBin.isEmpty(), "ffmpeg is required");
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });

        const QString mp4Path = ui.dir.filePath("clip.mp4");
        {
            QProcess p;
            p.start(ffmpegBin, {
                "-y", "-loglevel", "error", "-f", "lavfi",
                "-i", "color=c=0x1e88e5:s=160x120:r=15:d=2.0",
                "-c:v", "mpeg4", "-pix_fmt", "yuv420p", "-movflags", "+faststart", mp4Path,
            });
            QVERIFY(p.waitForFinished(15000) && p.exitCode() == 0);
        }
        const QString origPngPath = ui.dir.filePath("orig_2400.png");
        QVERIFY(saveSolidPng(origPngPath, QColor("#208050"), 2400, 1800));

        const QString stepFile = ui.dir.filePath("progress_step.txt");
        const QString releaseVideo = ui.dir.filePath("release_video.flag");
        const QString releaseLive = ui.dir.filePath("release_live.flag");
        const QString releaseOrigOk = ui.dir.filePath("release_orig_ok.flag");
        const QString releaseOrigFail = ui.dir.filePath("release_orig_fail.flag");
        const QString mock = ui.dir.filePath("mock-media-corner.py");

        const auto js = [](const QString &s) {
            return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
        };
        const QByteArray script = QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import json, pathlib, shutil, sys, threading, time\n"
            "cache_dir = pathlib.Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
            "step_file = pathlib.Path(%1)\n"
            "rel_vid = pathlib.Path(%2)\n"
            "rel_live = pathlib.Path(%3)\n"
            "rel_ok = pathlib.Path(%4)\n"
            "rel_fail = pathlib.Path(%5)\n"
            "mp4 = pathlib.Path(%6)\n"
            "orig_png = pathlib.Path(%7)\n"
            "lock = threading.Lock()\n"
            "def emit(o):\n"
            "    with lock:\n"
            "        sys.stdout.write(json.dumps(o) + '\\n')\n"
            "        sys.stdout.flush()\n"
            "def handle_fetch(aid, tier):\n"
            "    if tier == 'video' and aid == 'vid-slow':\n"
            "        last_step = ''\n"
            "        for _ in range(500):\n"
            "            if step_file.exists():\n"
            "                st = step_file.read_text().strip()\n"
            "                if st != last_step:\n"
            "                    last_step = st\n"
            "                    if st == 'unknown':\n"
            "                        emit({'event': 'asset_progress', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video',\n"
            "                              'received': int(2.4 * 1024 * 1024), 'total': 0})\n"
            "                    elif st == 'known':\n"
            "                        emit({'event': 'asset_progress', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video',\n"
            "                              'received': int(4.5 * 1024 * 1024), 'total': int(12.0 * 1024 * 1024)})\n"
            "            if rel_vid.exists():\n"
            "                rel = 'videos/00/00/vid-slow.mp4'\n"
            "                dst = cache_dir / rel\n"
            "                dst.parent.mkdir(parents=True, exist_ok=True)\n"
            "                part = cache_dir / f'copying-{threading.get_ident()}'\n"
            "                shutil.copyfile(mp4, part); part.replace(dst)  # whole, as the real one\n"
            "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video',\n"
            "                      'cache_key': 'icloud|vid-slow', 'rel_path': rel})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "    elif tier == 'video' and aid == 'live-slow':\n"
            "        for _ in range(400):\n"
            "            if rel_live.exists():\n"
            "                rel = 'videos/00/00/live-slow.mp4'\n"
            "                dst = cache_dir / rel\n"
            "                dst.parent.mkdir(parents=True, exist_ok=True)\n"
            "                part = cache_dir / f'copying-{threading.get_ident()}'\n"
            "                shutil.copyfile(mp4, part); part.replace(dst)  # whole, as the real one\n"
            "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video',\n"
            "                      'cache_key': 'icloud|live-slow', 'rel_path': rel})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "    elif tier == 'original' and aid == 'zoom-ok':\n"
            "        for _ in range(400):\n"
            "            if rel_ok.exists():\n"
            "                rel = 'originals/00/00/zoom-ok.png'\n"
            "                dst = cache_dir / rel\n"
            "                dst.parent.mkdir(parents=True, exist_ok=True)\n"
            "                part = cache_dir / f'copying-{threading.get_ident()}'\n"
            "                shutil.copyfile(orig_png, part); part.replace(dst)  # whole, as the real one\n"
            "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'original',\n"
            "                      'cache_key': 'orig_zoom-ok', 'rel_path': rel})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "    elif tier == 'original' and aid == 'zoom-fail':\n"
            "        for _ in range(400):\n"
            "            if rel_fail.exists():\n"
            "                emit({'event': 'asset_failed', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'original',\n"
            "                      'reason': 'Original unavailable'})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "for raw in sys.stdin:\n"
            "    raw = raw.strip()\n"
            "    if not raw: continue\n"
            "    msg = json.loads(raw)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'protocol': 6})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'sync_start':\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 4, 'total': 4})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        tier = msg.get('tier', 'thumb')\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            threading.Thread(target=handle_fetch, args=(aid, tier), daemon=True).start()\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n").arg(js(stepFile), js(releaseVideo), js(releaseLive), js(releaseOrigOk),
                             js(releaseOrigFail), js(mp4Path), js(origPngPath)).toUtf8();
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QVERIFY(ui.init("corner-media", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            auto solidBytes = [](const QColor &c, int w, int h) {
                QImage img(w, h, QImage::Format_RGB32);
                img.fill(c);
                QByteArray out;
                QBuffer buf(&out);
                buf.open(QIODevice::WriteOnly);
                img.save(&buf, "PNG");
                return out;
            };
            const QByteArray blue = solidBytes(QColor("#2060c8"), 640, 480);
            const QByteArray green = solidBytes(QColor("#208050"), 640, 480);
            QVector<chitra::LightAsset> assets;
            auto add = [&](const QString &id, const QString &name, qint64 ts, int w, int h, quint8 flags,
                           const QByteArray &bytes) {
                chitra::LightAsset a;
                a.sourceId = "icloud"; a.assetId = id; a.filename = name;
                a.captureEpochMs = ts; a.localDay = 20261210; a.width = w; a.height = h;
                a.flags = flags; a.thumbChecksum = "th_" + id; a.originalChecksum = "orig_" + id;
                assets.push_back(a);
                return !cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", bytes).isEmpty()
                    && !cache.storeBytes(a.compositeKey(), chitra::CacheTier::Display, "png", bytes).isEmpty();
            };
            if (!add("vid-slow", "CLIP.MOV", 1796800004000LL, 640, 480, chitra::FlagVideo, blue)) return false;
            if (!add("live-slow", "LIVE.HEIC", 1796800003000LL, 640, 480, chitra::FlagLivePhoto, green)) return false;
            if (!add("zoom-ok", "ZOOM_OK.HEIC", 1796800002000LL, 2400, 1800, chitra::FlagNone, green)) return false;
            if (!add("zoom-fail", "ZOOM_FAIL.HEIC", 1796800001000LL, 2400, 1800, chitra::FlagNone, blue)) return false;
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 'live-slow';",
                                        nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        }, mock, true));

        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|vid-slow"));

        auto *canvas = named(ui.root, "viewerCanvas");
        auto *zoom = named(ui.root, "viewerZoom");
        auto *pill = named(ui.root, "viewerMediaStatusPill");
        auto *label = named(ui.root, "viewerMediaStatusLabel");
        auto *spinner = named(ui.root, "viewerMediaSpinner");
        auto *liveBtn = named(ui.root, "viewerLiveButton");
        auto *zoomLabel = named(ui.root, "viewerZoomLabel");
        QVERIFY(canvas && zoom && pill && label && spinner && liveBtn && zoomLabel);

        auto pixelAtScene = [&](const QPointF &pt) {
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((pt * frame.devicePixelRatio()).toPoint());
        };

        // 1. Video download: retained blue still, bottom-trailing corner ABOVE controls band.
        doubleClick(ui.window, ui.visibleTile("icloud|vid-slow"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_VERIFY(pill->isVisible());
        settle(ui.window);
        QCOMPARE(label->property("text").toString(), QString("Downloading video…"));
        const QPointF zoomCenter = zoom->mapToScene(QPointF(zoom->width() / 2, zoom->height() / 2));
        QTRY_VERIFY(isBluePixel(pixelAtScene(zoomCenter)));

        auto verifyAboveControlsBand = [&] {
            settle(ui.window);
            const QRectF cRect = canvas->mapRectToScene(canvas->boundingRect());
            const QRectF pRect = pill->mapRectToScene(pill->boundingRect());
            // Video controls bar occupies the bottom 78 px of viewerCanvas (16 loader margin + 16 bar margin + 46 height).
            QVERIFY2(pRect.bottom() <= cRect.bottom() - 80,
                     qPrintable(QString("video status too low: pill.bottom=%1 canvas.bottom=%2")
                                    .arg(pRect.bottom()).arg(cRect.bottom())));
            QVERIFY(pRect.left() > cRect.center().x() || cRect.width() < 560);
            QVERIFY(cRect.contains(pRect));
        };
        verifyAboveControlsBand();

        // Unknown-total progress: shows actual MB received, never invents a percentage.
        QVERIFY(writeFile(stepFile, "unknown"));
        QTRY_VERIFY(label->property("text").toString().contains("2.4 MB"));
        QVERIFY(!label->property("text").toString().contains('%'));
        // Accessible name stays static across progress ticks (no per-tick spam).
        QCOMPARE(pill->property("accessibleStateText").toString(), QString("Downloading video…"));

        // Known-total progress: shows received / total MB.
        QVERIFY(writeFile(stepFile, "known"));
        QTRY_VERIFY(label->property("text").toString().contains("4.5")
                    && label->property("text").toString().contains("12.0"));
        QCOMPARE(pill->property("accessibleStateText").toString(), QString("Downloading video…"));
        QVERIFY(ui.snapshot("slow-video-corner"));

        // Narrow window: still stays above controls band and inside canvas.
        ui.window->resize(520, 520);
        waitForPlaced(ui.window, pill);
        verifyAboveControlsBand();
        ui.window->resize(1024, 700);
        waitForPlaced(ui.window, canvas);

        // Release video: status clears and playback controls appear.
        QVERIFY(writeFile(releaseVideo, "go"));
        QTRY_VERIFY_WITH_TIMEOUT(!pill->isVisible(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "videoControlsBar") != nullptr, 5000);

        // 2. Live Photo: quiet until clicked; clicking LIVE shows one corner status (button stays "LIVE").
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("live-slow"));
        QVERIFY(liveBtn->isVisible());
        QVERIFY(!pill->isVisible());
        click(ui.window, liveBtn);
        QTRY_VERIFY(ui.backend->viewerMediaLoading());
        QTRY_VERIFY(pill->isVisible());
        QCOMPARE(label->property("text").toString(), QString("Loading Live Photo…"));
        QVERIFY(writeFile(releaseLive, "go"));
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerLivePlaying(), 5000);
        QTRY_VERIFY(!pill->isVisible());

        // 3. Zoomed full-resolution original: unobtrusive corner status, never overlaps zoom %.
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("zoom-ok"));
        QTRY_COMPARE(ui.backend->viewerDisplayWidth(), 640);
        // Zoom in past display derivative (1:1 exceeds 640px display width on 2400px photo).
        pressKey(ui.window, Qt::Key_1);
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        QTRY_VERIFY(zoom->property("needsFullRes").toBool());
        QTRY_VERIFY(pill->isVisible());
        QCOMPARE(label->property("text").toString(), QString("Loading full resolution…"));
        QVERIFY(zoomLabel->isVisible());

        // Verify zero overlap with viewerZoomLabel even at narrow width.
        ui.window->resize(440, 520);
        waitForPlaced(ui.window, pill);
        {
            const QRectF pRect = pill->mapRectToScene(pill->boundingRect());
            const QRectF zRect = zoomLabel->mapRectToScene(zoomLabel->boundingRect());
            const QRectF cRect = canvas->mapRectToScene(canvas->boundingRect());
            QVERIFY2(!pRect.intersects(zRect), "corner status overlapped viewerZoomLabel on narrow window");
            QVERIFY(cRect.contains(pRect));
        }
        const qreal zoomBefore = zoom->property("zoomScale").toReal();
        QVERIFY(writeFile(releaseOrigOk, "go"));
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerOriginalReady(), 5000);
        QTRY_VERIFY(!pill->isVisible());
        QCOMPARE(zoom->property("zoomScale").toReal(), zoomBefore);

        // 4. Failed original clears cleanly without blocking zoom.
        ui.window->resize(1024, 700);
        waitForPlaced(ui.window, canvas);
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("zoom-fail"));
        QTRY_COMPARE(ui.backend->viewerDisplayWidth(), 640);
        pressKey(ui.window, Qt::Key_1);
        QTRY_VERIFY(zoom->property("userZoomed").toBool());
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        QTRY_VERIFY(zoom->property("needsFullRes").toBool());
        QTRY_VERIFY(ui.backend->viewerOriginalLoading());
        QTRY_VERIFY(pill->isVisible());
        QVERIFY(writeFile(releaseOrigFail, "go"));
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerOriginalFailed(), 5000);
        QTRY_VERIFY(!pill->isVisible());
        QVERIFY(zoom->property("userZoomed").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #177: errors (corrupt cached photo, hostile remote video error, uncached while signed out)
    // become static readable corner errors with stopped spinner, plain text, keyboard/click Retry, and
    // successful recovery, while cached offline media still opens without error.
    void viewerCornerStatusErrorsAndRecovery() {
        // Part A: a downloaded photo whose cached display image is corrupt + keyboard Retry + focus recovery.
        {
            UiHarness ui;
            QString corruptDisplay;
            QVERIFY(ui.init("corner-cache-errors", "en", false, [&](const QString &dataDir, const QString &rootDir) {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                    return false;
                const QString corruptPath = QDir(rootDir).filePath("corrupt.png");
                if (!writeFile(corruptPath, "not a valid png file"))
                    return false;
                QImage blue(120, 90, QImage::Format_RGB32);
                blue.fill(QColor("#2060c8"));
                QByteArray blueBytes;
                QBuffer buf(&blueBytes);
                buf.open(QIODevice::WriteOnly);
                blue.save(&buf, "PNG");

                chitra::LightAsset a1;
                a1.sourceId = "icloud"; a1.assetId = "corrupt"; a1.filename = "corrupt.png";
                a1.captureEpochMs = 1796800002000LL; a1.localDay = 20261210;
                a1.width = 120; a1.height = 90; a1.thumbChecksum = "th_corrupt";
                if (!fixtures::seedAssets(db, "icloud", {a1}, {{a1.assetId, corruptPath}}))
                    return false;
                chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
                corruptDisplay = cache.lookupPath(a1.compositeKey(), chitra::CacheTier::Display, false);
                return !corruptDisplay.isEmpty()
                    && !cache.storeBytes("th_corrupt", chitra::CacheTier::Thumb, "png", blueBytes).isEmpty();
            }));

            auto *zoom = named(ui.root, "viewerZoom");
            auto *viewerImg = named(ui.root, "viewerImage");
            auto *pill = named(ui.root, "viewerMediaStatusPill");
            auto *label = named(ui.root, "viewerMediaStatusLabel");
            auto *spinner = named(ui.root, "viewerMediaSpinner");
            auto *retryBtn = named(ui.root, "viewerMediaRetryButton");
            QVERIFY(zoom && viewerImg && pill && label && spinner && retryBtn);

            auto pixelAtCenter = [&] {
                const QPointF center = zoom->mapToScene(QPointF(zoom->width() / 2, zoom->height() / 2));
                const QImage frame = grabScene(ui.window);
                return frame.pixelColor((center * frame.devicePixelRatio()).toPoint());
            };

            QTRY_VERIFY(ui.visibleTile("icloud|corrupt"));
            doubleClick(ui.window, ui.visibleTile("icloud|corrupt"));
            QTRY_VERIFY(ui.backend->viewerOpen());
            QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|corrupt"));
            QTRY_COMPARE(viewerImg->property("status").toInt(), 3); // Image.Error
            QTRY_VERIFY(pill->isVisible());
            waitForPlaced(ui.window, pill);
            QVERIFY(!spinner->property("running").toBool());
            QTRY_VERIFY(retryBtn->isVisible() && inViewport(retryBtn, ui.root));
            QCOMPARE(label->property("text").toString(), QString("Couldn’t load this photo."));
            // Cached blue thumbnail stays visible underneath the error instead of a gray placeholder.
            QTRY_VERIFY(isBluePixel(pixelAtCenter()));

            // Repair the cached file on disk and recover via keyboard Tab + Return on Retry.
            QVERIFY(saveSolidPng(corruptDisplay, QColor("#208050"), 120, 90));
            for (int i = 0; i < 20 && !retryBtn->hasActiveFocus(); ++i)
                pressKey(ui.window, Qt::Key_Tab);
            QVERIFY2(retryBtn->hasActiveFocus(), "Tab did not reach viewerMediaRetryButton");
            pressKey(ui.window, Qt::Key_Return);
            QTRY_COMPARE_WITH_TIMEOUT(viewerImg->property("status").toInt(), 1, 5000);
            QTRY_VERIFY(!pill->isVisible());
            QVERIFY(!retryBtn->hasActiveFocus());
            QTRY_VERIFY(isGreenPixel(pixelAtCenter()));
        }

        // Part B: Remote hostile HTML error stays plain text + fits width + Retry recovers;
        //         uncached media fails while signed out (needs_login) while cached offline opens.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            int httpHits = 0;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                ++httpHits;
                while (QTcpSocket *s = server.nextPendingConnection())
                    s->abort();
            });

            UiHarness ui;
            const QString stateFile = ui.dir.filePath("auth_mode.txt");
            const QString attemptFile = ui.dir.filePath("video_attempt.txt");
            const QString mock = ui.dir.filePath("mock-errors-sync.py");
            const QString redPng = ui.dir.filePath("recovered.png");
            QVERIFY(saveSolidPng(redPng, QColor("#d02040"), 160, 120));
            const QString mp4Path = ui.dir.filePath("recovered.mp4");
            const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
            QVERIFY(!ffmpegBin.isEmpty());
            {
                QProcess p;
                p.start(ffmpegBin, {"-y", "-loglevel", "error", "-f", "lavfi",
                                    "-i", "color=c=0x1e88e5:s=160x120:r=15:d=1.0",
                                    "-c:v", "mpeg4", "-pix_fmt", "yuv420p", mp4Path});
                QVERIFY(p.waitForFinished(15000) && p.exitCode() == 0);
            }
            QVERIFY(writeFile(stateFile, "needs_login"));

            const auto js = [](const QString &s) {
                return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
            };
            const QString hostileErr = QStringLiteral(
                "<img src=\"http://127.0.0.1:%1/evil.png\"><b>Download failed with a very long diagnostic message "
                "that must stay bounded inside the corner status pill even on narrow windows.</b>")
                .arg(server.serverPort());
            const QByteArray script = QStringLiteral(
                "#!/usr/bin/env python3\n"
                "import json, pathlib, shutil, sys\n"
                "cache_dir = pathlib.Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
                "state_file = pathlib.Path(%1)\n"
                "attempt_file = pathlib.Path(%2)\n"
                "red_png = pathlib.Path(%3)\n"
                "mp4 = pathlib.Path(%4)\n"
                "hostile = %5\n"
                "def emit(o): sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
                "for raw in sys.stdin:\n"
                "    raw = raw.strip()\n"
                "    if not raw: continue\n"
                "    msg = json.loads(raw)\n"
                "    cmd = msg.get('cmd')\n"
                "    if cmd == 'hello':\n"
                "        emit({'event': 'hello', 'protocol': 6})\n"
                "    elif cmd == 'auth_resume':\n"
                "        emit({'event': 'auth_state', 'state': state_file.read_text().strip()})\n"
                "    elif cmd == 'sync_start':\n"
                "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 3, 'total': 3})\n"
                "    elif cmd == 'fetch_assets':\n"
                "        tier = msg.get('tier', 'thumb')\n"
                "        for aid in msg.get('asset_ids', []):\n"
                "            if tier == 'video' and aid == 'vid-err':\n"
                "                n = int(attempt_file.read_text().strip()) if attempt_file.exists() else 0\n"
                "                attempt_file.write_text(str(n + 1))\n"
                "                if n == 0:\n"
                "                    emit({'event': 'asset_failed', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video', 'reason': hostile})\n"
                "                else:\n"
                "                    rel = 'videos/00/00/vid-err.mp4'\n"
                "                    dst = cache_dir / rel\n"
                "                    dst.parent.mkdir(parents=True, exist_ok=True)\n"
                "                    part = cache_dir / 'copying'\n"
                "                    shutil.copyfile(mp4, part); part.replace(dst)  # whole, as the real one\n"
                "                    emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video',\n"
                "                          'cache_key': 'icloud|vid-err', 'rel_path': rel})\n"
                "            elif tier == 'display' and aid == 'photo-uncached':\n"
                "                rel = 'display/00/00/photo-uncached.png'\n"
                "                dst = cache_dir / rel\n"
                "                dst.parent.mkdir(parents=True, exist_ok=True)\n"
                "                part = cache_dir / 'copying'\n"
                "                shutil.copyfile(red_png, part); part.replace(dst)  # whole, as the real one\n"
                "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'display',\n"
                "                      'cache_key': 'icloud|photo-uncached', 'rel_path': rel})\n"
                "    elif cmd == 'shutdown':\n"
                "        emit({'event': 'shutdown', 'ok': True})\n"
                "        break\n").arg(js(stateFile), js(attemptFile), js(redPng), js(mp4Path), js(hostileErr)).toUtf8();
            QVERIFY(writeFile(mock, script));
            QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

            QVERIFY(ui.init("corner-signedout", "en", false, [&](const QString &dataDir, const QString &rootDir) {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                    return false;
                chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
                QImage green(160, 120, QImage::Format_RGB32); green.fill(QColor("#208050"));
                QByteArray greenBytes; QBuffer buf(&greenBytes); buf.open(QIODevice::WriteOnly); green.save(&buf, "PNG");

                QVector<chitra::LightAsset> assets;
                auto make = [](const QString &id, const QString &name, qint64 ts, quint8 flags) {
                    chitra::LightAsset a;
                    a.sourceId = "icloud"; a.assetId = id; a.filename = name;
                    a.captureEpochMs = ts; a.localDay = 20261210; a.width = 160; a.height = 120;
                    a.flags = flags; a.thumbChecksum = "th_" + id;
                    return a;
                };
                assets << make("photo-cached", "CACHED.PNG", 1796800003000LL, chitra::FlagNone);
                assets << make("photo-uncached", "UNCACHED.PNG", 1796800002000LL, chitra::FlagNone);
                assets << make("vid-err", "VID.MOV", 1796800001000LL, chitra::FlagVideo);
                if (!fixtures::seedAssets(db, "icloud", assets))
                    return false;
                return !cache.storeBytes("th_photo-cached", chitra::CacheTier::Thumb, "png", greenBytes).isEmpty()
                    && !cache.storeBytes("icloud|photo-cached", chitra::CacheTier::Display, "png", greenBytes).isEmpty()
                    && !cache.storeBytes("th_vid-err", chitra::CacheTier::Thumb, "png", greenBytes).isEmpty()
                    && !cache.storeBytes("icloud|vid-err", chitra::CacheTier::Display, "png", greenBytes).isEmpty();
            }, mock, true));

            QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
            auto *canvas = named(ui.root, "viewerCanvas");
            auto *viewerImg = named(ui.root, "viewerImage");
            auto *pill = named(ui.root, "viewerMediaStatusPill");
            auto *label = named(ui.root, "viewerMediaStatusLabel");
            auto *spinner = named(ui.root, "viewerMediaSpinner");
            auto *retryBtn = named(ui.root, "viewerMediaRetryButton");
            QVERIFY(canvas && viewerImg && pill && label && spinner && retryBtn);
            QSignalSpy spun(spinner, SIGNAL(runningChanged()));

            // Cached photo still opens while signed out with zero error.
            QTRY_VERIFY(ui.visibleTile("icloud|photo-cached"));
            doubleClick(ui.window, ui.visibleTile("icloud|photo-cached"));
            QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
            QVERIFY(!pill->isVisible());

            // Uncached photo fails immediately while signed out (no endless busy).
            pressKey(ui.window, Qt::Key_Right);
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("photo-uncached"));
            QTRY_COMPARE(viewerImg->property("status").toInt(), 3);
            QTRY_VERIFY(pill->isVisible());
            QVERIFY(!spinner->property("running").toBool());
            QVERIFY(retryBtn->isVisible());

            // Uncached video fails immediately while signed out (no endless busy).
            pressKey(ui.window, Qt::Key_Right);
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("vid-err"));
            QTRY_VERIFY(pill->isVisible());
            QVERIFY(!spinner->property("running").toBool());
            QCOMPARE(spun.count(), 0); // not even for an instant, on the way to either error
            QVERIFY(retryBtn->isVisible());

            // Sign back in -> Retry triggers hostile HTML error on attempt 1 -> plain text, bounded width,
            // zero HTTP hits -> second Retry succeeds and clears error!
            QVERIFY(writeFile(stateFile, "authenticated"));
            ui.backend->retryAuth();
            QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
            click(ui.window, retryBtn);
            QTRY_VERIFY(label->property("text").toString().contains("<img"));
            QCOMPARE(label->property("textFormat").toInt(), int(Qt::PlainText));
            settle(ui.window);
            QVERIFY(canvas->mapRectToScene(canvas->boundingRect()).contains(pill->mapRectToScene(pill->boundingRect())));
            QTest::qWait(150);
            QCOMPARE(httpHits, 0);
            QVERIFY(!spinner->property("running").toBool());

            // Second Retry recovers video cleanly.
            click(ui.window, retryBtn);
            QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerMediaUrl().isEmpty(), 5000);
            QTRY_VERIFY(!pill->isVisible());

            // Step back to uncached photo and Retry -> recovers red image cleanly.
            click(ui.window, named(ui.root, "viewerPrevButton"));
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("photo-uncached"));
            QTRY_COMPARE_WITH_TIMEOUT(viewerImg->property("status").toInt(), 1, 5000);
            QTRY_VERIFY(!pill->isVisible());
        }
    }

    // #177: rapid navigation cancels/resets prior asset's timer and status; late completions never
    // leak old progress, old errors, or old pixels under the new asset's identity.
    void viewerCornerStatusRapidNavigationNoStaleState() {
        UiHarness ui;
        const QString releaseA = ui.dir.filePath("release_a.flag");
        const QString releaseC = ui.dir.filePath("release_c.flag");
        const QString failA = ui.dir.filePath("fail_a.flag");
        const QString mock = ui.dir.filePath("mock-rapid-nav.py");
        const QString redPng = ui.dir.filePath("red_a.png");
        const QString amberPng = ui.dir.filePath("amber_c.png");
        QVERIFY(saveSolidPng(redPng, QColor("#d02040"), 160, 120));
        QVERIFY(saveSolidPng(amberPng, QColor("#c88a20"), 160, 120));

        const auto js = [](const QString &s) {
            return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
        };
        const QByteArray script = QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import json, pathlib, shutil, sys, threading, time\n"
            "cache_dir = pathlib.Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
            "rel_a, fail_a, rel_c = pathlib.Path(%1), pathlib.Path(%2), pathlib.Path(%3)\n"
            "red_png, amber_png = pathlib.Path(%4), pathlib.Path(%5)\n"
            "lock = threading.Lock()\n"
            "def emit(o):\n"
            "    with lock:\n"
            "        sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
            "def deliver(aid, tier):\n"
            "    if tier != 'display': return\n"
            "    if aid == 'slow-a':\n"
            "        for _ in range(400):\n"
            "            if fail_a.exists():\n"
            "                emit({'event': 'asset_failed', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'display', 'reason': 'Late A error'})\n"
            "                return\n"
            "            if rel_a.exists():\n"
            "                rel = 'display/00/00/slow-a.png'\n"
            "                dst = cache_dir / rel; dst.parent.mkdir(parents=True, exist_ok=True)\n"
            "                part = cache_dir / f'copying-{threading.get_ident()}'\n"
            "                shutil.copyfile(red_png, part); part.replace(dst)  # whole, as the real one\n"
            "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'display', 'cache_key': 'icloud|slow-a', 'rel_path': rel})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "    elif aid == 'slow-c':\n"
            "        for _ in range(400):\n"
            "            if rel_c.exists():\n"
            "                rel = 'display/00/00/slow-c.png'\n"
            "                dst = cache_dir / rel; dst.parent.mkdir(parents=True, exist_ok=True)\n"
            "                part = cache_dir / f'copying-{threading.get_ident()}'\n"
            "                shutil.copyfile(amber_png, part); part.replace(dst)  # whole, as the real one\n"
            "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'display', 'cache_key': 'icloud|slow-c', 'rel_path': rel})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "for raw in sys.stdin:\n"
            "    raw = raw.strip()\n"
            "    if not raw: continue\n"
            "    msg = json.loads(raw)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello': emit({'event': 'hello', 'protocol': 6})\n"
            "    elif cmd == 'auth_resume': emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'sync_start': emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 3, 'total': 3})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            threading.Thread(target=deliver, args=(aid, msg.get('tier', 'thumb')), daemon=True).start()\n"
            "    elif cmd == 'shutdown': emit({'event': 'shutdown', 'ok': True}); break\n")
            .arg(js(releaseA), js(failA), js(releaseC), js(redPng), js(amberPng)).toUtf8();
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QVERIFY(ui.init("corner-rapid", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            auto solid = [](const QColor &c) {
                QImage img(160, 120, QImage::Format_RGB32); img.fill(c);
                QByteArray out; QBuffer buf(&out); buf.open(QIODevice::WriteOnly); img.save(&buf, "PNG");
                return out;
            };
            QVector<chitra::LightAsset> assets;
            auto make = [](const QString &id, qint64 ts) {
                chitra::LightAsset a;
                a.sourceId = "icloud"; a.assetId = id; a.filename = id + ".png";
                a.captureEpochMs = ts; a.localDay = 20261210; a.width = 160; a.height = 120;
                a.thumbChecksum = "th_" + id;
                return a;
            };
            assets << make("slow-a", 1796800003000LL) << make("cached-b", 1796800002000LL) << make("slow-c", 1796800001000LL);
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            return !cache.storeBytes("th_slow-a", chitra::CacheTier::Thumb, "png", solid(QColor("#d02040"))).isEmpty()
                && !cache.storeBytes("th_cached-b", chitra::CacheTier::Thumb, "png", solid(QColor("#208050"))).isEmpty()
                && !cache.storeBytes("icloud|cached-b", chitra::CacheTier::Display, "png", solid(QColor("#208050"))).isEmpty()
                && !cache.storeBytes("th_slow-c", chitra::CacheTier::Thumb, "png", solid(QColor("#2060c8"))).isEmpty();
        }, mock, true));

        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|slow-a"));
        auto *zoom = named(ui.root, "viewerZoom");
        auto *pill = named(ui.root, "viewerMediaStatusPill");
        auto *graceTimer = pill ? pill->findChild<QObject *>("viewerStatusGraceTimer") : nullptr;
        QVERIFY(zoom && pill && graceTimer);

        auto pixelAtCenter = [&] {
            const QPointF center = zoom->mapToScene(QPointF(zoom->width() / 2, zoom->height() / 2));
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((center * frame.devicePixelRatio()).toPoint());
        };

        // Open slow-a -> wait until corner pill is shown -> step to cached-b.
        doubleClick(ui.window, ui.visibleTile("icloud|slow-a"));
        QTRY_VERIFY(pill->isVisible());
        QTRY_VERIFY(isRedPixel(pixelAtCenter()));

        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("cached-b"));
        QVERIFY(!pill->isVisible());
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(viewerImg);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        QTRY_VERIFY(!graceTimer->property("running").toBool());
        QVERIFY(!pill->isVisible());
        QTRY_VERIFY(isGreenPixel(pixelAtCenter()));

        // Late failure for slow-a must NOT show an error or alter cached-b.
        QVERIFY(writeFile(failA, "fail"));
        QTest::qWait(150);
        QVERIFY(!pill->isVisible());
        QVERIFY(ui.backend->viewerImageError().isEmpty());
        QVERIFY(isGreenPixel(pixelAtCenter()));

        // Step to slow-c: blue preview shows (no stale green from cached-b), then close before ready.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("slow-c"));
        QTRY_VERIFY(isBluePixel(pixelAtCenter()));
        QTRY_VERIFY(pill->isVisible());

        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY(!pill->isVisible());
        QVERIFY(!graceTimer->property("running").toBool());

        // Release slow-c while viewer is closed -> no status appears over grid.
        QVERIFY(writeFile(releaseC, "go"));
        QTest::qWait(150);
        QVERIFY(!pill->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #177: dark/light theme, narrow/wide, sidebar/info drawer, Danish translation, and Arabic RTL
    // logical trailing corner placement.
    void viewerCornerStatusLayoutRtlAndAccessibility() {
        struct Case {
            const char *name;
            const char *lang;
            bool light;
            bool rtl;
            const char *expectedError;
        };
        const Case cases[] = {
            {"dark-da-ltr", "da", false, false, "Videoen er ikke hentet, og iCloud kan ikke nås."},
            {"light-ar-rtl", "ar", true, true, "هذا الفيديو غير منزّل، ولا يمكن الوصول إلى iCloud."},
        };

        for (const Case &c : cases) {
            UiHarness ui;
            QVERIFY(ui.init(QString("corner-%1").arg(c.name), c.lang, c.light,
                            [&](const QString &dataDir, const QString &rootDir) {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                    return false;
                chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
                QImage blue(200, 150, QImage::Format_RGB32); blue.fill(QColor("#2060c8"));
                QByteArray bytes; QBuffer buf(&bytes); buf.open(QIODevice::WriteOnly); blue.save(&buf, "PNG");
                chitra::LightAsset a;
                a.sourceId = "icloud"; a.assetId = "vid-off"; a.filename = "VID.MOV";
                a.captureEpochMs = 1796800001000LL; a.localDay = 20261210;
                a.width = 200; a.height = 150; a.flags = chitra::FlagVideo; a.thumbChecksum = "th_vid";
                return fixtures::seedAssets(db, "icloud", {a})
                    && !cache.storeBytes("th_vid", chitra::CacheTier::Thumb, "png", bytes).isEmpty()
                    && !cache.storeBytes("icloud|vid-off", chitra::CacheTier::Display, "png", bytes).isEmpty();
            }));

            QTRY_VERIFY(ui.visibleTile("icloud|vid-off"));
            doubleClick(ui.window, ui.visibleTile("icloud|vid-off"));
            QTRY_VERIFY(ui.backend->viewerOpen());

            auto *canvas = named(ui.root, "viewerCanvas");
            auto *pill = named(ui.root, "viewerMediaStatusPill");
            auto *label = named(ui.root, "viewerMediaStatusLabel");
            auto *retryBtn = named(ui.root, "viewerMediaRetryButton");
            QVERIFY(canvas && pill && label && retryBtn);
            QTRY_VERIFY(pill->isVisible());
            QCOMPARE(label->property("text").toString(), QString::fromUtf8(c.expectedError));
            QCOMPARE(pill->property("accessibleStateText").toString(), QString::fromUtf8(c.expectedError));

            auto checkBounds = [&](const char *where) {
                settle(ui.window);
                const QRectF cRect = canvas->mapRectToScene(canvas->boundingRect());
                const QRectF pRect = pill->mapRectToScene(pill->boundingRect());
                QVERIFY2(cRect.contains(pRect), qPrintable(QString("%1 %2: pill outside canvas").arg(c.name, where)));
                QVERIFY2(pRect.bottom() <= cRect.bottom() - 80,
                         qPrintable(QString("%1 %2: pill inside controls band").arg(c.name, where)));
                if (c.rtl) {
                    QVERIFY2(pRect.left() - cRect.left() <= 20 && pRect.left() - cRect.left() <= cRect.right() - pRect.right() + 1,
                             qPrintable(QString("%1 %2: RTL pill not on left trailing edge").arg(c.name, where)));
                } else {
                    QVERIFY2(cRect.right() - pRect.right() <= 20 && cRect.right() - pRect.right() <= pRect.left() - cRect.left() + 1,
                             qPrintable(QString("%1 %2: LTR pill not on right trailing edge").arg(c.name, where)));
                }
            };

            checkBounds("wide-default");
            // Open Info drawer + narrow window, verify pill still stays in trailing corner inside canvas.
            pressKey(ui.window, Qt::Key_I);
            QTRY_VERIFY(ui.backend->info()->isOpen());
            ui.window->resize(760, 560);
            waitForPlaced(ui.window, pill);
            checkBounds("narrow-info-open");
            if (c.rtl)
                QVERIFY(ui.snapshot("rtl-light-corner"));

            // Collapse sidebar and re-check.
            pressKey(ui.window, Qt::Key_S);
            waitForPlaced(ui.window, pill);
            checkBounds("sidebar-collapsed");
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    void infoPanelScalesAndExposureFits() {
        UiHarness ui;
        QVERIFY(ui.init("info-panel-scale", "en", false, [](const QString &dataDir, const QString &rootDir) {
            if (!seedInfoCatalog(dataDir, rootDir))
                return false;
            // Overwrite info-0's thumb with all 5 EXIF exposure tags (long values) so infoExposure renders.
            auto be16 = [](quint16 v) { return QByteArray(1, char(v >> 8)) + QByteArray(1, char(v & 0xff)); };
            auto be32 = [&](quint32 v) { return be16(quint16(v >> 16)) + be16(quint16(v & 0xffff)); };
            auto entry = [&](quint16 tag, quint16 type, quint32 count, quint32 valOrOff) {
                return be16(tag) + be16(type) + be32(count) + be32(valOrOff);
            };
            const QByteArray make("Sony\0\0", 6);
            const QByteArray model("ILCE-7CM2\0", 10);
            const quint32 ifd0Size = 2 + 3 * 12 + 4;
            const quint32 makeOff = 8 + ifd0Size;
            const quint32 modelOff = makeOff + quint32(make.size());
            const quint32 exifIfdOff = modelOff + quint32(model.size());
            const quint32 exifIfdSize = 2 + 5 * 12 + 4;
            const quint32 ratOff = exifIfdOff + exifIfdSize;
            QByteArray tiff("MM\x00\x2a\x00\x00\x00\x08", 8);
            tiff += be16(3);
            tiff += entry(0x010F, 2, quint32(make.size()), makeOff);
            tiff += entry(0x0110, 2, quint32(model.size()), modelOff);
            tiff += entry(0x8769, 4, 1, exifIfdOff);
            tiff += be32(0) + make + model;
            tiff += be16(5);
            tiff += entry(0x829A, 5, 1, ratOff);          // ExposureTime 1/1250
            tiff += entry(0x829D, 5, 1, ratOff + 8);      // FNumber f/1.8 (178/100)
            tiff += entry(0x8827, 3, 1, 12800u << 16);    // ISO 12800 (SHORT left-aligned in 4B value field)
            tiff += entry(0x9204, 10, 1, ratOff + 16);    // ExposureBias -1.3 EV (-13/10)
            tiff += entry(0xA405, 3, 1, 120u << 16);      // FocalLength35mm 120 mm
            tiff += be32(0);
            tiff += be32(1) + be32(1250);
            tiff += be32(178) + be32(100);
            tiff += be32(quint32(-13)) + be32(10);

            QImage img(96, 72, QImage::Format_RGB32);
            img.fill(QColor("#d04040"));
            QByteArray jpeg;
            QBuffer buf(&jpeg);
            buf.open(QIODevice::WriteOnly);
            if (!img.save(&buf, "JPEG"))
                return false;
            const QByteArray payload = QByteArray("Exif\0\0", 6) + tiff;
            jpeg = jpeg.left(2) + QByteArray("\xff\xe1", 2) + be16(quint16(payload.size() + 2)) + payload + jpeg.mid(2);
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            return !cache.storeBytes("t-info-0", chitra::CacheTier::Thumb, "jpg", jpeg).isEmpty();
        }));
        auto *first = ui.visibleTile("icloud|info-0");
        QVERIFY(first);
        click(ui.window, first);
        QTRY_COMPARE(ui.backend->focusedIndex(), 0);
        ui.backend->info()->setOpen(true);
        QTRY_VERIFY(named(ui.root, "infoPanel") && named(ui.root, "infoPanel")->isVisible());
        auto *drawer = named(ui.root, "infoPanel");
        QTRY_VERIFY(named(drawer, "infoMap") && named(drawer, "infoMap")->isVisible());
        auto *map = named(drawer, "infoMap");

        // Baseline windows (1250x900 and 1440x900) keep exact 300px drawer and 104px map height.
        for (const QSize base : {QSize(1250, 900), QSize(1440, 900)}) {
            ui.window->resize(base);
            QTRY_COMPARE(ui.root->size().toSize(), base);
            settle(ui.window);
            QCOMPARE(int(drawer->width()), 300);
            QCOMPARE(int(map->height()), 104);
        }

        // Large monitor widens drawer (<= 360) and grows offline map preview height.
        ui.window->resize(2080, 1386);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(2080, 1386));
        settle(ui.window);
        QVERIFY2(drawer->width() > 330 && drawer->width() <= 360, qPrintable(QString::number(drawer->width())));
        QVERIFY2(map->height() > 125, qPrintable(QString::number(map->height())));

        // Narrow minimum window requires all 5 exposure labels visible, inside strip, and non-overlapping.
        ui.window->resize(720, 480);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        settle(ui.window);
        auto *exposure = named(drawer, "infoExposure");
        QTRY_VERIFY(exposure && exposure->isVisible());
        const QRectF stripRect = sceneRect(exposure).adjusted(-0.5, -0.5, 0.5, 0.5);
        QList<QQuickItem *> labels;
        std::function<void(QQuickItem *)> collect = [&](QQuickItem *item) {
            for (auto *child : item->childItems()) {
                if (child->isVisible() && child->property("text").isValid() && !child->property("text").toString().isEmpty())
                    labels.append(child);
                collect(child);
            }
        };
        collect(exposure);
        QCOMPARE(labels.size(), 5);
        std::sort(labels.begin(), labels.end(), [](QQuickItem *a, QQuickItem *b) {
            return sceneRect(a).left() < sceneRect(b).left();
        });
        QQuickItem *truncated = nullptr;
        for (int i = 0; i < labels.size(); ++i) {
            const QRectF r = sceneRect(labels[i]);
            QVERIFY2(stripRect.contains(r), qPrintable(QStringLiteral("label %1 outside strip").arg(labels[i]->property("text").toString())));
            const qreal painted = labels[i]->property("paintedWidth").toReal();
            QVERIFY2(painted <= labels[i]->width() + 0.5,
                     qPrintable(QStringLiteral("label %1 painted=%2 > width=%3")
                                    .arg(labels[i]->property("text").toString())
                                    .arg(painted).arg(labels[i]->width())));
            if (i > 0)
                QVERIFY2(r.left() >= sceneRect(labels[i - 1]).right() - 0.5, "exposureStrip labels overlap");
            if (!truncated && labels[i]->property("truncated").toBool())
                truncated = labels[i];
        }
        // Any truncated exposure value exposes its full text in a plain-text tooltip on hover.
        QVERIFY2(truncated, "expected at least one truncated exposure label at 720x480");
        QTest::mouseMove(ui.window, sceneRect(truncated).center().toPoint());
        auto *tip = truncated->findChild<QObject *>("infoExposureTip");
        QVERIFY(tip);
        QTRY_VERIFY(tip->property("visible").toBool());
        QCOMPARE(tip->property("text").toString(), truncated->property("text").toString());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void viewerVideoAndSlideshowScaleAcrossMonitors() {
        const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
        QVERIFY2(!ffmpegBin.isEmpty(), "ffmpeg is required (dependency of qt6-multimedia-ffmpeg)");

        UiHarness ui;
        const QString vidMp4Path = ui.dir.filePath("sample_scale.mp4");
        QProcess p;
        p.start(ffmpegBin, {
            QStringLiteral("-y"), QStringLiteral("-loglevel"), QStringLiteral("error"),
            QStringLiteral("-f"), QStringLiteral("lavfi"),
            QStringLiteral("-i"), QStringLiteral("color=c=0x1e88e5:s=160x120:r=15:d=3.0"),
            QStringLiteral("-c:v"), QStringLiteral("mpeg4"),
            QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
            QStringLiteral("-movflags"), QStringLiteral("+faststart"),
            vidMp4Path,
        });
        QVERIFY(p.waitForFinished(15000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0);
        QFile vidFile(vidMp4Path);
        QVERIFY(vidFile.open(QIODevice::ReadOnly));
        const QByteArray vidBytes = vidFile.readAll();

        QVERIFY(ui.init("viewer-tier2-scale", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            auto solidPng = [](const QColor &color) {
                QImage img(160, 120, QImage::Format_RGB32);
                img.fill(color);
                QByteArray out;
                QBuffer buf(&out);
                buf.open(QIODevice::WriteOnly);
                img.save(&buf, "PNG");
                return out;
            };
            const QByteArray posterBlue = solidPng(QColor("#2060c8"));
            const QByteArray posterGreen = solidPng(QColor("#20a050"));
            chitra::LightAsset v;
            v.sourceId = "icloud"; v.assetId = "vid-0"; v.filename = "clip.mp4";
            v.localDay = 20261210; v.captureEpochMs = 1796904000000LL;
            v.width = 160; v.height = 120; v.flags = chitra::FlagVideo;
            chitra::LightAsset ph;
            ph.sourceId = "icloud"; ph.assetId = "ph-1"; ph.filename = "two.png";
            ph.localDay = 20261210; ph.captureEpochMs = 1796903000000LL;
            ph.width = 160; ph.height = 120;
            if (!fixtures::seedAssets(db, "icloud", {v, ph}))
                return false;
            return !cache.storeBytes("icloud|vid-0", chitra::CacheTier::Thumb, "png", posterBlue).isEmpty()
                && !cache.storeBytes("icloud|vid-0", chitra::CacheTier::Display, "png", posterBlue).isEmpty()
                && !cache.storeBytes("icloud|vid-0", chitra::CacheTier::Video, "mp4", vidBytes).isEmpty()
                && !cache.storeBytes("icloud|ph-1", chitra::CacheTier::Thumb, "png", posterGreen).isEmpty()
                && !cache.storeBytes("icloud|ph-1", chitra::CacheTier::Display, "png", posterGreen).isEmpty();
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        ui.backend->openViewer(0);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QQuickItem *controls = nullptr;
        QQuickItem *nextBtn = nullptr;
        QTRY_VERIFY((controls = named(ui.root, "videoControlsBar")) != nullptr);
        QTRY_VERIFY((nextBtn = named(ui.root, "viewerNextButton")) != nullptr);

        // Baseline 1440x900 keeps exact 40px nav buttons and 620x46 controls bar.
        ui.window->resize(1440, 900);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(1440, 900));
        settle(ui.window);
        QCOMPARE(int(nextBtn->width()), 40);
        QCOMPARE(int(controls->width()), 620);
        QCOMPARE(int(controls->height()), 46);

        // Large monitor 2560x1440 scales nav buttons (48px) and video controls bar.
        ui.window->resize(2560, 1440);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(2560, 1440));
        settle(ui.window);
        QCOMPARE(int(nextBtn->width()), 48);
        QVERIFY(controls->width() > 740.0);
        QVERIFY(controls->height() > 48.0);

        // Wayland-valid narrow state (780x480 with sidebar + Info drawer open -> canvas ~320px)
        // collapses Mute to icon-only with tooltip while keeping seek slider usable.
        ui.window->setProperty("sidebarOpen", true);
        ui.backend->info()->setOpen(true);
        ui.window->resize(780, 480);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(780, 480));
        settle(ui.window);
        auto *muteBtn = named(controls, "videoMuteButton");
        auto *muteIcon = named(muteBtn, "videoMuteIcon");
        auto *slider = named(controls, "videoSeekSlider");
        QVERIFY(muteBtn && muteIcon && slider);
        QTRY_VERIFY(muteIcon->isVisible());
        QVERIFY2(slider->width() >= 50.0, qPrintable(QString::number(slider->width())));
        QTest::mouseMove(ui.window, sceneRect(muteBtn).center().toPoint());
        auto *muteTip = QQmlProperty(muteBtn, "ToolTip.toolTip", qmlContext(muteBtn)).read().value<QObject *>();
        QTRY_VERIFY(muteTip && muteTip->property("visible").toBool());
        QCOMPARE(QQmlProperty(muteBtn, "ToolTip.text", qmlContext(muteBtn)).read().toString(), QString("Mute (M)"));
        const bool wasMuted = ui.window->property("videoMuted").toBool();
        click(ui.window, muteBtn);
        QTRY_COMPARE(ui.window->property("videoMuted").toBool(), !wasMuted);
        ui.backend->info()->setOpen(false);
        settle(ui.window);

        // Slideshow decodeSize updates reactively when the window grows (leave offscreen FullScreen first),
        // retains the visible blue slide (no black flash), and advances to the distinguishable green slide.
        ui.window->resize(1120, 740);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(1120, 740));
        ui.backend->startSlideshow();
        QObject *show = nullptr;
        QTRY_VERIFY((show = slideshowPopup(ui.root)) != nullptr);
        QTRY_VERIFY(show->property("shownKey").toString() == "icloud|vid-0" && !show->property("fading").toBool());
        const auto centerPixel = [&] {
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor(frame.width() / 2, frame.height() / 2);
        };
        QTRY_VERIFY([&] { const QColor c = centerPixel(); return c.blue() > c.red() * 2 && c.blue() > 150; }());
        if (QLibraryInfo::version() >= QVersionNumber(6, 8)) {
            auto *frontLayer = qvariant_cast<QQuickItem *>(show->property("front"));
            QVERIFY(frontLayer);
            auto *frontImg = findItem(frontLayer, [](QQuickItem *i) { return i->inherits("QQuickImage"); });
            QVERIFY(frontImg);
            QTRY_VERIFY(frontImg->property("retainWhileLoading").toBool());
        }
        const QSize smallDecode = show->property("decodeSize").toSize();
        QVERIFY(smallDecode.width() > 0 && smallDecode.height() > 0);
        ui.window->showNormal();
        ui.window->resize(2560, 1440);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(2560, 1440));
        QTRY_VERIFY(show->property("decodeSize").toSize().width() >= qMax(smallDecode.width(), 2560));
        // Visible slide stays blue (never drops to black) and keeps its identity across decodeSize upgrade.
        {
            const QColor c = centerPixel();
            QVERIFY2(c.blue() > c.red() * 2 && c.blue() > 150, qPrintable(c.name()));
        }
        QCOMPARE(show->property("shownKey").toString(), QString("icloud|vid-0"));
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|vid-0"));
        pressKey(ui.window, Qt::Key_Right);
        QTRY_VERIFY(show->property("shownKey").toString() == "icloud|ph-1" && !show->property("fading").toBool());
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|ph-1"));
        QTRY_VERIFY([&] { const QColor c = centerPixel(); return c.green() > c.red() * 2 && c.green() > c.blue() + 50 && c.green() > 120; }());
        ui.backend->stopSlideshow("");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS(ViewerUiTests)

#include "ui_tests_viewer.moc"
