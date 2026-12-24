// Click-through UI tests: gestures. Run with `chitra_ui_tests GestureUiTests [testFunction...]`.
#include "ui_test_support.h"
#include "infopanel.h"
#include "mapcontroller.h"

class GestureUiTests : public UiTestBase {
    Q_OBJECT

private slots:
    // A touchpad pinch zooms the map around the fingers, both ways, without the zoom of
    // the scroll libinput reports just before it. The map had no pinch handler, so
    // pinching on a Wayland touchpad did nothing.
    void mapTouchpadPinchZoomsAroundFingers() {
        UiHarness ui;
        QVERIFY(ui.init("map-pinch", "en", false, seedInfoCatalog));
        click(ui.window, named(ui.root, "navMap"));
        auto *map = ui.backend->mapController();
        QTRY_VERIFY(!map->loading());
        auto *surface = named(ui.root, "mapPanArea");
        QVERIFY(surface);
        settle(ui.window);
        InputClock clock;
        QVERIFY(clock.drive(surface));
        map->setCenterAndZoom(10, 20, 4);
        const QPointF local(surface->width() * 0.7, surface->height() * 0.35);
        const auto lonLatAt = [&] {
            const double worldPx = 256.0 * std::pow(2.0, map->zoom());
            const double wx = (map->centerLon() + 180.0) / 360.0 + (local.x() - map->viewportWidth() / 2) / worldPx;
            const double latRad = map->centerLat() * M_PI / 180.0;
            const double wy = (1.0 - std::log(std::tan(latRad) + 1.0 / std::cos(latRad)) / M_PI) / 2.0
                              + (local.y() - map->viewportHeight() / 2) / worldPx;
            return QPointF(wx, wy);
        };
        const QPointF before = lonLatAt();

        // Spread the fingers to x1.5 in 10 steps: about 0.6 zoom levels in.
        touchpadPinch(ui.window, surface->mapToScene(local), QList<qreal>(10, 0.05));
        const double zoomedIn = map->zoom();
        QVERIFY2(zoomedIn > 4.5 && zoomedIn < 4.9, qPrintable(QString::number(zoomedIn)));
        const QPointF after = lonLatAt();
        const double driftPx = QLineF(before, after).length() * 256.0 * std::pow(2.0, zoomedIn);
        QVERIFY2(driftPx < 1.0, qPrintable(QStringLiteral("point under fingers moved %1 px").arg(driftPx)));

        // Pinch closed zooms back out.
        touchpadPinch(ui.window, surface->mapToScene(local), QList<qreal>(10, -0.05));
        QVERIFY2(map->zoom() < zoomedIn - 0.5, qPrintable(QString::number(map->zoom())));

        // libinput often starts a pinch as a short two-finger scroll, which zooms the map
        // the other way first. The pinch takes that back: only the pinch's zoom remains.
        map->setCenterAndZoom(10, 20, 4);
        touchpadScroll(ui.window, surface->mapToScene(local), -40, 10);
        QVERIFY2(map->zoom() < 3.5, qPrintable(QString::number(map->zoom())));
        touchpadPinch(ui.window, surface->mapToScene(local), QList<qreal>(10, 0.05));
        const double expected = 4 + std::log2(1.5);
        QVERIFY2(std::abs(map->zoom() - expected) < 0.02,
                 qPrintable(QStringLiteral("zoom %1, expected %2").arg(map->zoom()).arg(expected)));

        // A deliberate scroll zoom long before a pinch is kept.
        map->setCenterAndZoom(10, 20, 4);
        touchpadScroll(ui.window, surface->mapToScene(local), -40, 10);
        const double scrolled = map->zoom();
        clock.advance(150);
        touchpadPinch(ui.window, surface->mapToScene(local), QList<qreal>(10, 0.05));
        QVERIFY2(std::abs(map->zoom() - (scrolled + expected - 4)) < 0.02, qPrintable(QString::number(map->zoom())));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void mapFilmstripTouchpadScroll_data() { scrubberViewportAndReflow_data(); }

    // The previous Places fixture had only two photos: the filmstrip never needed
    // to scroll, so the default Flickable's tiny rounded Wayland deltas escaped.
    void mapFilmstripTouchpadScroll() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("map-filmstrip-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        [](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            QImage image(160, 120, QImage::Format_RGB32);
            image.fill(QColor("#208050"));
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            if (!image.save(&buffer, "PNG"))
                return false;
            const QString path = cache.storeBytes("filmstrip-green", chitra::CacheTier::Thumb, "png", bytes);
            if (path.isEmpty())
                return false;
            QVector<chitra::LightAsset> assets;
            for (int i = 0; i < 96; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("strip-%1").arg(i);
                a.filename = a.assetId + ".JPG";
                a.thumbChecksum = "filmstrip-green";
                a.width = 160;
                a.height = 120;
                a.localDay = 20260710;
                a.captureEpochMs = 1783641600000LL - i * 1000;
                assets.push_back(a);
                if (!db.recordCacheEntry(a.compositeKey(), chitra::CacheTier::Display,
                                         QDir(cache.cacheRoot()).relativeFilePath(path), bytes.size(), 1000))
                    return false;
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            for (const auto &a : assets) {
                if (!db.setAssetLocation("icloud", a.assetId, 38.7139, -9.1334))
                    return false;
            }
            return true;
        }));
        click(ui.window, named(ui.root, "navMap"));
        auto *map = ui.backend->mapController();
        QTRY_VERIFY(!map->loading());
        QTRY_VERIFY(named(ui.root, "mapPin_0"));
        clickNamed(ui.window, ui.root, "mapPin_0");
        QTRY_VERIFY(map->drawerOpen());
        QTRY_COMPARE(map->drawerPhotos().size(), 96);
        auto *strip = named(ui.root, "mapDrawerList");
        QVERIFY(strip);
        settle(ui.window);
        auto *scroller = strip->findChild<QObject *>("mapDrawerWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        strip->setProperty("contentX", strip->property("originX"));
        const qreal zoom = map->zoom();
        const auto x = [&] { return strip->property("contentX").toReal(); };
        const auto at = [&] { return strip->mapToScene(QPointF(strip->width() / 2, strip->height() / 2)); };
        const qreal start = x();
        // A slow 0.25-pixel/event gesture must move smoothly, even though pixelDelta
        // rounds every event to zero. This is a distance assertion, not a timing one.
        touchpadScroll(ui.window, at(), -3, 20, 8, Qt::Horizontal);
        const qreal precise = x() - start;
        QVERIFY2(precise > 10 && precise < 30, qPrintable(QString("small swipe moved %1 px").arg(precise)));

        const qreal beforeFlick = x();
        touchpadScroll(ui.window, at(), -180, 10, 8, Qt::Horizontal);
        QVERIFY(x() - beforeFlick > 400);
        const qreal released = x();
        QTRY_VERIFY(x() > released + 20); // coast after the fingers lift
        // Touching slowly in the other direction interrupts the coast immediately.
        const qreal beforeReverse = x();
        touchpadScroll(ui.window, at(), 3, 20, 8, Qt::Horizontal);
        QVERIFY(x() < beforeReverse);

        QTRY_VERIFY(!scroller->property("coasting").toBool());
        const qreal beforeWheel = x();
        waylandWheel(ui.window, strip, -1);
        QTRY_VERIFY(x() > beforeWheel + 50); // a vertical mouse notch also traverses the strip
        QTRY_VERIFY(!scroller->property("easing").toBool());
        const qreal minimum = strip->property("originX").toReal();
        const qreal maximum = minimum + strip->property("contentWidth").toReal() - strip->width();
        for (int i = 0; i < 8; ++i)
            touchpadScroll(ui.window, at(), -12000, 1, 0, Qt::Horizontal);
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QVERIFY(x() >= minimum && x() <= maximum + 0.5);
        touchpadScroll(ui.window, at(), 3, 20, 8, Qt::Horizontal);
        QTRY_VERIFY(x() < maximum - 10); // recover from the end of the strip
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QCOMPARE(map->zoom(), zoom);

        // A visible thumbnail still opens that exact asset and its actual pixels.
        QQuickItem *tile = findItem(strip, [&](QQuickItem *i) {
            return i->objectName().startsWith("mapDrawerTile_") && inViewport(i, strip);
        });
        QVERIFY(tile);
        const QString key = mapProperty(tile, "modelData").value("compositeKey").toString();
        QVERIFY(!key.isEmpty());
        click(ui.window, tile);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), key);
        auto *viewer = named(ui.root, "viewerImage");
        QVERIFY(viewer);
        QTRY_COMPARE(viewer->property("status").toInt(), 1);
        const auto green = [&] {
            const QImage frame = grabScene(ui.window);
            const QPoint point = (viewer->mapToScene(QPointF(viewer->width() / 2, viewer->height() / 2))
                                  * frame.devicePixelRatio()).toPoint();
            return frame.rect().contains(point) && isGreenPixel(frame.pixelColor(point));
        };
        QTRY_VERIFY(green());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13. Mouse-wheel scrolling behaves like a web page. A notch as Wayland delivers it
    //     (angleDelta 120 plus a ~15 px pixelDelta, no phase, from the seat's "touchpad"
    //     device) must scroll a full notch, not the 33 px of the touchpad path; it eases over
    //     several frames instead of jumping; fast spins go further per notch than slow ones;
    //     reversing turns straight around; and the top bound holds.
    void wheelScrollsLikeAWebPage() {
        UiHarness ui;
        QVERIFY(ui.init("wheel-scroll", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QTRY_VERIFY(grid->property("count").toInt() > 50);
        InputClock clock;
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        QVERIFY(clock.drive(scroller));
        auto y = [grid] { return grid->property("contentY").toReal(); };
        auto settle = [&] {
            QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
            clock.advance(300); // the next wheel event starts a new, separate spin
        };

        // One slow notch: a full step, reached through intermediate frames.
        const qreal y0 = y();
        waylandWheel(ui.window, grid, -1);
        QSet<int> intermediate;
        for (int i = 0; i < 40; ++i) {
            QTest::qWait(8);
            intermediate.insert(int(y()));
        }
        settle();
        const qreal notch = y() - y0;
        QVERIFY2(notch >= 100.0, qPrintable(QStringLiteral("Wayland wheel notch moved only %1 px").arg(notch)));
        intermediate.remove(int(y0));
        intermediate.remove(int(y()));
        QVERIFY2(intermediate.size() >= 3,
                 qPrintable(QStringLiteral("Wheel step jumped instead of easing (%1 intermediate positions)")
                                .arg(intermediate.size())));

        // An X11-style notch (angleDelta only) scrolls the same way.
        const qreal y1 = y();
        wheel(ui.window, grid, -120);
        settle();
        QVERIFY2(qAbs((y() - y1) - notch) < 1.0,
                 qPrintable(QStringLiteral("angle-only notch %1 px vs Wayland notch %2 px").arg(y() - y1).arg(notch)));

        // Six slow notches vs six fast ones: spin speed sets scroll speed.
        const qreal slowStart = y();
        for (int i = 0; i < 6; ++i) {
            waylandWheel(ui.window, grid, -1, 300);
            QTest::qWait(300);
        }
        settle();
        const qreal slow = y() - slowStart;
        const qreal fastStart = y();
        for (int i = 0; i < 6; ++i) {
            waylandWheel(ui.window, grid, -1, 15);
            QTest::qWait(15);
        }
        settle();
        const qreal fast = y() - fastStart;
        QVERIFY2(slow >= 5 * notch, qPrintable(QStringLiteral("slow spin moved %1 px").arg(slow)));
        QVERIFY2(fast >= 2 * slow,
                 qPrintable(QStringLiteral("fast spin %1 px should go much further than slow %2 px").arg(fast).arg(slow)));

        // Reversing mid-ease turns around at once instead of finishing the downward ease.
        for (int i = 0; i < 4; ++i) {
            waylandWheel(ui.window, grid, -1, 15);
            QTest::qWait(15);
        }
        const qreal beforeReverse = y();
        waylandWheel(ui.window, grid, 1, 15);
        settle();
        QVERIFY2(y() < beforeReverse,
                 qPrintable(QStringLiteral("reverse notch ended at %1, below %2").arg(y()).arg(beforeReverse)));

        // Spinning back up stops exactly at the top, never past it.
        for (int i = 0; i < 80; ++i) {
            waylandWheel(ui.window, grid, 1, 15);
            QTest::qWait(15);
            const qreal cy = y();
            const qreal oy = grid->property("originY").toReal();
            QVERIFY2(cy >= oy - 0.5,
                     qPrintable(QStringLiteral("wheel top bound overshot: contentY=%1 originY=%2 atYBeginning=%3")
                                    .arg(cy).arg(oy).arg(grid->property("atYBeginning").toBool())));
        }
        QTRY_VERIFY(grid->property("atYBeginning").toBool());
        QCOMPARE(y(), grid->property("originY").toReal());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13b. Two-finger touchpad scrolling is as quick as the wheel. Recorded on a MacBook
    //      trackpad under Hyprland (Omarchy's 0.4 scroll_factor), a fast flick is ~10
    //      events of ~15 px and moved the grid only ~330 px: a couple of rows. Now a slow
    //      swipe tracks the unrounded finger distance, a flick goes several screens by
    //      coasting after the fingers lift, landing the fingers stops the coast, and the
    //      top bound holds.
    void touchpadScrollIsPreciseAndCoasts() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("touchpad-scroll", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QTRY_VERIFY(grid->property("count").toInt() > 50);
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        settle(ui.window);
        const QPointF at = grid->mapToScene(QPointF(grid->width() / 2, grid->height() / 2));
        auto y = [grid] { return grid->property("contentY").toReal(); };
        // A slow swipe of quarter-pixel steps: pixelDelta rounds those to 0, so only the
        // unrounded angleDelta moves the view. Too slow to coast even if the events bunch up.
        const qreal y0 = y();
        touchpadScroll(ui.window, at, -3, 20, 8);
        const qreal slowEnd = y();
        QVERIFY2(qAbs((slowEnd - y0) - 15.0) <= 2.0,
                 qPrintable(QStringLiteral("20 quarter-pixel steps moved %1 px, expected 15").arg(slowEnd - y0)));
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        QCOMPARE(y(), slowEnd);

        // A fast flick keeps going after the fingers lift, then comes to rest.
        const qreal flickStart = y();
        touchpadScroll(ui.window, at, -180, 10, 8);
        const qreal atLift = y();
        QTRY_VERIFY2(y() > atLift + 1.0, "the view stopped dead when the fingers lifted");
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        const qreal flick = y() - flickStart;
        QVERIFY2(flick >= 3 * grid->height(),
                 qPrintable(QStringLiteral("a fast flick moved only %1 px (%2 px viewport)")
                                .arg(flick).arg(grid->height())));

        // Fingers landing mid-coast stop it where they land. Resting fingers send nothing
        // (Qt Wayland passes on no hold gesture), so landing shows up as a few tiny moves,
        // often in the coast's own direction: those must not relaunch it.
        touchpadScroll(ui.window, at, -180, 10, 8);
        QTest::qWait(40);
        touchpadScroll(ui.window, at, -6, 4, 8);
        const qreal caught = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - caught) < 0.5, qPrintable(QStringLiteral("coast went on %1 px").arg(y() - caught)));

        // Flicking again mid-coast in the same direction does build up speed.
        touchpadScroll(ui.window, at, -180, 10, 8);
        QTest::qWait(40);
        const qreal second = y();
        touchpadScroll(ui.window, at, -180, 10, 8);
        // Without the carry the two flicks differ only by a frame's rounding; with it the
        // second goes about a quarter further.
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        QVERIFY2(y() - second > 1.1 * flick,
                 qPrintable(QStringLiteral("a repeated flick moved %1 px, a single one %2 px").arg(y() - second).arg(flick)));

        // Flicking back up stops exactly at the top, never past it.
        for (int i = 0; i < 40 && !grid->property("atYBeginning").toBool(); ++i) {
            touchpadScroll(ui.window, at, 240, 10, 8);
            for (int f = 0; f < 10; ++f) {
                QTest::qWait(16);
                const qreal cy = y();
                const qreal oy = grid->property("originY").toReal();
                QVERIFY2(cy >= oy - 0.5,
                         qPrintable(QStringLiteral("touchpad top bound overshot: contentY=%1 originY=%2 coasting=%3 atYBeginning=%4")
                                        .arg(cy).arg(oy)
                                        .arg(scroller->property("coasting").toBool())
                                        .arg(grid->property("atYBeginning").toBool())));
            }
        }
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        QCOMPARE(y(), grid->property("originY").toReal());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13b'. The touchpad gain undoes a Hyprland scroll_factor below 1 (Omarchy sets 0.4)
    //       and nothing else: on stock Hyprland and other desktops touchpad deltas arrive
    //       unscaled, and a 3x gain made them scroll ~3x too fast (#182). The mouse wheel
    //       moves the same distance everywhere.
    void touchpadGainFollowsHyprlandScrollFactor_data() {
        QTest::addColumn<qreal>("factor");
        QTest::addColumn<qreal>("expected");
        // 20 events of a quarter compositor pixel each.
        QTest::newRow("omarchy-0.4") << 0.4 << 15.0;
        QTest::newRow("hyprland-0.5") << 0.5 << 12.0;
        QTest::newRow("hyprland-1.5") << 1.5 << 5.0;
        QTest::newRow("no-hyprland") << 0.0 << 5.0;
    }

    void touchpadGainFollowsHyprlandScrollFactor() {
        QFETCH(qreal, factor);
        QFETCH(qreal, expected);
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = factor;
        QVERIFY(ui.init("touchpad-gain", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        QVERIFY(scroller);
        QTRY_VERIFY(grid->property("count").toInt() > 50);
        settle(ui.window);
        const QPointF at = grid->mapToScene(QPointF(grid->width() / 2, grid->height() / 2));
        auto y = [grid] { return grid->property("contentY").toReal(); };

        // Slow enough that the speed boost never starts and nothing coasts.
        const qreal y0 = y();
        touchpadScroll(ui.window, at, -3, 20, 8);
        QVERIFY2(qAbs((y() - y0) - expected) <= 1.0,
                 qPrintable(QStringLiteral("20 quarter-pixel steps moved %1 px, expected %2").arg(y() - y0).arg(expected)));
        QVERIFY(!scroller->property("coasting").toBool());

        // One slow notch eases exactly pixelsPerNotch, whatever the touchpad factor.
        const qreal y1 = y();
        waylandWheel(ui.window, grid, -1);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QVERIFY2(qAbs((y() - y1) - 140.0) <= 0.5,
                 qPrintable(QStringLiteral("a wheel notch moved %1 px, expected 140").arg(y() - y1)));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13c. Regression for #179: scrolling up to the top of a variable-height ListView
    //      when originY is still a negative estimate (before row 0 is built). Clamping
    //      once before writing contentY writes the stale negative originY; when Qt
    //      refills row 0 during that write, originY rebases to 0 while contentY can stay
    //      negative, leaving a blank gap above the newest photos.
    void scrollUpToTopClampsWhenOriginRebases() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("top-bound-origin-rebase", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        QTRY_VERIFY(grid->property("count").toInt() > 50);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        settle(ui.window);

        auto *initialTile = ui.visibleTile("icloud|2026-12-0");
        QVERIFY(initialTile);
        const qreal expectedTopTileY = initialTile->mapToItem(grid, QPointF(0, 0)).y();
        const QPointF at = grid->mapToScene(QPointF(grid->width() / 2, grid->height() / 2));
        auto y = [grid] { return grid->property("contentY").toReal(); };
        auto origin = [grid] { return grid->property("originY").toReal(); };

        // Scroll down through heterogeneous rows, then scroll back up to a position near
        // the top where row 0 is not yet instantiated and originY is a negative estimate.
        auto positionWithNegativeOrigin = [&]() -> bool {
            QMetaObject::invokeMethod(grid, "positionViewAtBeginning");
            QTest::qWait(20);
            for (qreal py = 200.0; py <= 2000.0; py += 200.0) {
                grid->setProperty("contentY", py);
                QTest::qWait(8);
            }
            for (qreal py = 2000.0; py > 310.0; py -= 180.0) {
                grid->setProperty("contentY", py);
                QTest::qWait(8);
            }
            grid->setProperty("contentY", 310.0);
            return origin() < -10.0;
        };

        // 1. Direct touchpad swipe crossing the top bound in one step.
        QVERIFY2(positionWithNegativeOrigin(),
                 qPrintable(QStringLiteral("expected negative estimated originY, got %1").arg(origin())));
        const qreal estimatedBeforeTouch = origin();
        touchpadScroll(ui.window, at, 1800, 1, 0);
        for (int f = 0; f < 6; ++f) {
            QVERIFY2(y() >= origin() - 0.5,
                     qPrintable(QStringLiteral("touchpad swipe left contentY=%1 above rebased originY=%2 (was %3)")
                                    .arg(y()).arg(origin()).arg(estimatedBeforeTouch)));
            QTest::qWait(16);
        }
        QCOMPARE(y(), origin());
        QVERIFY(grid->property("atYBeginning").toBool());
        QVERIFY(!scroller->property("coasting").toBool());
        auto *tileAfterTouch = ui.visibleTile("icloud|2026-12-0");
        QVERIFY(tileAfterTouch);
        QVERIFY2(qAbs(tileAfterTouch->mapToItem(grid, QPointF(0, 0)).y() - expectedTopTileY) <= 1.0,
                 qPrintable(QStringLiteral("top tile shifted from y=%1 to y=%2")
                                .arg(expectedTopTileY)
                                .arg(tileAfterTouch->mapToItem(grid, QPointF(0, 0)).y())));
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest asset after touchpad top clamp");

        // 2. Mouse-wheel ease crossing the top bound when originY rebases.
        QVERIFY2(positionWithNegativeOrigin(),
                 qPrintable(QStringLiteral("expected negative estimated originY, got %1").arg(origin())));
        const qreal estimatedBeforeWheel = origin();
        for (int i = 0; i < 6; ++i)
            waylandWheel(ui.window, grid, 1, 10);
        for (int f = 0; f < 25; ++f) {
            QTest::qWait(16);
            QVERIFY2(y() >= origin() - 0.5,
                     qPrintable(QStringLiteral("wheel ease left contentY=%1 above rebased originY=%2 (was %3)")
                                    .arg(y()).arg(origin()).arg(estimatedBeforeWheel)));
        }
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QCOMPARE(y(), origin());
        QVERIFY(grid->property("atYBeginning").toBool());
        auto *tileAfterWheel = ui.visibleTile("icloud|2026-12-0");
        QVERIFY(tileAfterWheel);
        QVERIFY2(qAbs(tileAfterWheel->mapToItem(grid, QPointF(0, 0)).y() - expectedTopTileY) <= 1.0,
                 qPrintable(QStringLiteral("top tile shifted after wheel from y=%1 to y=%2")
                                .arg(expectedTopTileY)
                                .arg(tileAfterWheel->mapToItem(grid, QPointF(0, 0)).y())));
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest asset after wheel top clamp");

        // 3. Touchpad coast crossing the top bound after a fast upward flick.
        QVERIFY2(positionWithNegativeOrigin(),
                 qPrintable(QStringLiteral("expected negative estimated originY, got %1").arg(origin())));
        grid->setProperty("contentY", 520.0);
        touchpadScroll(ui.window, at, 140, 4, 8);
        for (int f = 0; f < 40; ++f) {
            QTest::qWait(16);
            QVERIFY2(y() >= origin() - 0.5,
                     qPrintable(QStringLiteral("touchpad coast left contentY=%1 above rebased originY=%2 coasting=%3")
                                    .arg(y()).arg(origin()).arg(scroller->property("coasting").toBool())));
        }
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QCOMPARE(y(), origin());
        QVERIFY(grid->property("atYBeginning").toBool());
        auto *tileAfterCoast = ui.visibleTile("icloud|2026-12-0");
        QVERIFY(tileAfterCoast);
        QVERIFY2(qAbs(tileAfterCoast->mapToItem(grid, QPointF(0, 0)).y() - expectedTopTileY) <= 1.0,
                 qPrintable(QStringLiteral("top tile shifted after coast from y=%1 to y=%2")
                                .arg(expectedTopTileY)
                                .arg(tileAfterCoast->mapToItem(grid, QPointF(0, 0)).y())));
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest asset after coast top clamp");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13d. Two-finger touchpad and mouse-wheel scrolling in the left sidebar must match
    //      the main grid's responsiveness: unrounded sub-pixel steps, acceleration, coasting
    //      after lift, slow-touch stop, clean bounds clamping, and clickable scrolled albums.
    void sidebarTouchpadAndWheelScroll() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("sidebar-scroll", "en", false, [](const QString &dataDir, const QString &rootDir) {
            const QString cacheDir = QDir(rootDir).filePath("cache");
            QDir().mkpath(cacheDir);
            const QString bluePath = QDir(cacheDir).filePath("thumbs/bl/ue/blue.png");
            const QString redPath = QDir(cacheDir).filePath("thumbs/re/dd/red.png");
            QDir().mkpath(QFileInfo(bluePath).absolutePath());
            QDir().mkpath(QFileInfo(redPath).absolutePath());
            if (!saveSolidPng(bluePath, QColor("#1971c2"), 120, 90)
                || !saveSolidPng(redPath, QColor("#d9480f"), 120, 90)) {
                return false;
            }

            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0});

            QVector<chitra::LightAsset> assets;
            // Seed enough library photos that gridList itself overflows vertically, so
            // asserting gridList.contentY stays put during sidebar scroll is meaningful.
            for (int i = 0; i < 80; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("lib-%1").arg(i, 3, 10, QChar('0'));
                a.filename = a.assetId + ".jpg";
                a.thumbChecksum = (i == 35) ? "cs-red" : "cs-blue";
                a.editedChecksum = a.thumbChecksum;
                a.localDay = 20260701 - (i / 10);
                a.captureEpochMs = 1782864000000LL - i * 60000LL;
                a.width = 120;
                a.height = 90;
                assets.push_back(a);
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            db.recordCacheEntry("cs-blue", chitra::CacheTier::Thumb, "thumbs/bl/ue/blue.png", 1024, 1000);
            db.recordCacheEntry("cs-red", chitra::CacheTier::Thumb, "thumbs/re/dd/red.png", 1024, 1000);

            // Seed 45 user albums so sidebarScroll has several screens of content.
            for (int i = 0; i < 45; ++i) {
                const QString albumId = QString("alb-%1").arg(i, 2, 10, QChar('0'));
                const QString assetId = QString("lib-%1").arg(i, 3, 10, QChar('0'));
                const qint64 updatedMs = 1782864000000LL - i * 3600000LL;
                db.upsertAlbum({"icloud", albumId, "PrimarySync", "album",
                                QString("Album %1").arg(i, 2, 10, QChar('0')),
                                "", i, true, assetId, 1, updatedMs});
                db.replaceAlbumAssets("icloud", albumId, {assetId});
            }
            return true;
        }));

        useDefaultWindowSize(ui.window);
        auto *scroll = named(ui.root, "sidebarScroll");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(scroll && grid);
        QTRY_VERIFY(ui.backend->userAlbums().size() == 45);
        QTRY_VERIFY(scroll->property("contentHeight").toReal() > scroll->height() * 2.0);
        QTRY_VERIFY(grid->property("contentHeight").toReal() > grid->height());
        auto *firstAlbum = named(ui.root, "userAlbum_0");
        QVERIFY(firstAlbum);
        QTRY_VERIFY(inViewport(firstAlbum, scroll));
        settle(ui.window);

        auto *scroller = scroll->findChild<QObject *>("sidebarWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));

        const qreal initialGridY = grid->property("contentY").toReal();
        const auto y = [scroll] { return scroll->property("contentY").toReal(); };
        const auto maxY = [scroll] {
            return qMax<qreal>(0.0, scroll->property("contentHeight").toReal() - scroll->height());
        };
        // Send events directly over an album row inside userAlbumsList.
        const QPointF atAlbum = firstAlbum->mapToScene(QPointF(firstAlbum->width() / 2, firstAlbum->height() / 2));

        // 1. Slow quarter-pixel steps: pixelDelta rounds to 0, so only unrounded angleDelta
        //    moves the sidebar smoothly without coasting.
        const qreal y0 = y();
        touchpadScroll(ui.window, atAlbum, -3, 20, 8);
        const qreal slowEnd = y();
        QVERIFY2(qAbs((slowEnd - y0) - 15.0) <= 2.0,
                 qPrintable(QStringLiteral("sidebar 20 quarter-pixel steps moved %1 px, expected 15")
                                .arg(slowEnd - y0)));
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        QCOMPARE(y(), slowEnd);

        // 2. Fast flick accelerates and keeps coasting after fingers lift, then settles.
        const qreal flickStart = y();
        touchpadScroll(ui.window, atAlbum, -180, 10, 8);
        const qreal atLift = y();
        QVERIFY2(atLift - flickStart > 350.0,
                 qPrintable(QStringLiteral("sidebar fast flick moved only %1 px at lift").arg(atLift - flickStart)));
        QTRY_VERIFY2(y() > atLift + 1.0, "sidebar stopped dead when the fingers lifted");
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        const qreal flickEnd = y();
        QVERIFY2(flickEnd <= maxY() + 0.5 && flickEnd >= 0.0,
                 qPrintable(QStringLiteral("sidebar settled out of bounds: %1 (max %2)").arg(flickEnd).arg(maxY())));

        // 3. Slow same-direction touch mid-coast stops it immediately without relaunching.
        scroll->setProperty("contentY", 0);
        touchpadScroll(ui.window, atAlbum, -180, 10, 8);
        QTest::qWait(40);
        touchpadScroll(ui.window, atAlbum, -6, 4, 8);
        const qreal caught = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - caught) < 0.5,
                 qPrintable(QStringLiteral("sidebar coast continued %1 px after slow touch").arg(y() - caught)));

        // 4. Mouse-wheel notch eases smoothly without changing touchpad behavior.
        scroll->setProperty("contentY", 0);
        waylandWheel(ui.window, firstAlbum, -1);
        QTRY_VERIFY(y() > 50.0);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QVERIFY2(y() >= 100.0 && y() <= 180.0,
                 qPrintable(QStringLiteral("sidebar wheel notch settled at %1 px").arg(y())));

        // 5. Bottom and top bounds clamp cleanly and recover on reversal.
        for (int i = 0; i < 6; ++i)
            touchpadScroll(ui.window, atAlbum, -12000, 1, 0);
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QVERIFY2(qAbs(y() - maxY()) <= 0.5,
                 qPrintable(QStringLiteral("sidebar bottom clamp %1 != max %2").arg(y()).arg(maxY())));
        touchpadScroll(ui.window, atAlbum, 3, 20, 8);
        QVERIFY2(y() < maxY() - 10.0, "sidebar failed to scroll up from bottom bound");

        for (int i = 0; i < 6; ++i)
            touchpadScroll(ui.window, atAlbum, 12000, 1, 0);
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QVERIFY2(qAbs(y()) <= 0.5,
                 qPrintable(QStringLiteral("sidebar top clamp left contentY=%1").arg(y())));

        // 6. Scrolling the sidebar never moves the photo grid.
        QCOMPARE(grid->property("contentY").toReal(), initialGridY);

        // 7. Scrolling down to a deep album and clicking it opens that exact album and pixels.
        auto *targetAlbum = named(ui.root, "userAlbum_35");
        QVERIFY(targetAlbum);
        QVERIFY(!inViewport(targetAlbum, scroll));
        for (int i = 0; i < 6 && !inViewport(targetAlbum, scroll); ++i) {
            touchpadScroll(ui.window, atAlbum, -120, 8, 8);
            QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        }
        QVERIFY2(inViewport(targetAlbum, scroll), "scrolled album row never entered sidebar viewport");
        click(ui.window, targetAlbum);
        QTRY_COMPARE(ui.backend->activeView(), QString("album"));
        QTRY_COMPARE(ui.backend->activeAlbumId(), QString("alb-35"));
        ui.verifyTileRenderedColor("icloud|lib-035", isRedPixel, "scrolled album photo rendered red");

        // 8. Scrolling over the album sort ComboBox scrolls the sidebar without changing sort order.
        scroll->setProperty("contentY", 0);
        auto *sortCombo = named(ui.root, "albumSortCombo");
        QVERIFY(sortCombo && inViewport(sortCombo, scroll));
        const QString sortBefore = ui.backend->albumSortOrder();
        const QPointF atCombo = sortCombo->mapToScene(QPointF(sortCombo->width() / 2, sortCombo->height() / 2));
        touchpadScroll(ui.window, atCombo, -3, 20, 8);
        QVERIFY2(qAbs(y() - 15.0) <= 2.0,
                 qPrintable(QStringLiteral("scrolling over albumSortCombo moved %1 px, expected 15").arg(y())));
        QCOMPARE(ui.backend->albumSortOrder(), sortBefore);

        // 9. Collapsing the sidebar mid-coast stops coasting and keeps contentY put.
        scroll->setProperty("contentY", 0);
        touchpadScroll(ui.window, atAlbum, -180, 10, 8);
        QVERIFY(scroller->property("coasting").toBool());
        pressKey(ui.window, Qt::Key_S);
        QTRY_VERIFY(!scroll->isVisible());
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        const qreal hiddenY = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - hiddenY) < 0.5, "sidebar moved while collapsed");
        pressKey(ui.window, Qt::Key_S);
        QTRY_VERIFY(scroll->isVisible());

        // 10. Keyboard focus reveal (revealSidebarItem) cancels any active scrolling,
        //     both when the focused row is already visible and when it is off-screen.
        auto *recentRow = named(ui.root, "navRecent");
        QVERIFY(recentRow);

        // 10a. Already-visible row focused mid-ease must stop the ease immediately.
        grid->forceActiveFocus();
        scroll->setProperty("contentY", 0);
        settle(ui.window);
        QVERIFY(inViewport(recentRow, scroll));
        for (int i = 0; i < 4; ++i)
            waylandWheel(ui.window, firstAlbum, -1);
        QVERIFY2(scroller->property("easing").toBool(),
                 qPrintable(QStringLiteral("easing=false enabled=%1 scrollVis=%2 y=%3 maxY=%4 firstAlbumScene=(%5,%6)")
                                .arg(scroller->property("enabled").toBool())
                                .arg(scroll->isVisible())
                                .arg(y())
                                .arg(maxY())
                                .arg(firstAlbum->mapToScene(QPointF(firstAlbum->width() / 2, firstAlbum->height() / 2)).x())
                                .arg(firstAlbum->mapToScene(QPointF(firstAlbum->width() / 2, firstAlbum->height() / 2)).y())));
        QVERIFY(inViewport(recentRow, scroll));
        recentRow->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY2(!scroller->property("easing").toBool(),
                 "focusing an already-visible sidebar row left wheel ease running");
        const qreal stoppedEaseY = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - stoppedEaseY) < 0.5,
                 qPrintable(QStringLiteral("sidebar drifted %1 px after focusing visible row mid-ease")
                                .arg(y() - stoppedEaseY)));
        QVERIFY(inViewport(recentRow, scroll));

        // 10b. Already-visible row focused mid-coast must stop the coast before it scrolls away.
        grid->forceActiveFocus();
        scroll->setProperty("contentY", 0);
        touchpadScroll(ui.window, atAlbum, -60, 4, 8);
        QVERIFY(scroller->property("coasting").toBool());
        QVERIFY2(inViewport(recentRow, scroll), "navRecent should still be visible at coast start");
        recentRow->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY2(!scroller->property("coasting").toBool(),
                 "focusing an already-visible sidebar row left touchpad coast running");
        const qreal stoppedCoastY = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - stoppedCoastY) < 0.5,
                 qPrintable(QStringLiteral("sidebar drifted %1 px after focusing visible row mid-coast")
                                .arg(y() - stoppedCoastY)));
        QVERIFY(inViewport(recentRow, scroll));

        // 10c. Off-screen row focused mid-coast stops coasting and scrolls into view.
        grid->forceActiveFocus();
        scroll->setProperty("contentY", 0);
        touchpadScroll(ui.window, atAlbum, -180, 10, 8);
        QVERIFY(scroller->property("coasting").toBool());
        QVERIFY(!inViewport(recentRow, scroll));
        recentRow->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(!scroller->property("coasting").toBool());
        QTRY_VERIFY(inViewport(recentRow, scroll));

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13e. Sibling scrollable pane (InfoPanel) uses the same WheelScroller so touchpad
    //      swipes track sub-pixel steps and coast smoothly there too.
    void infoPanelTouchpadScroll() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("info-scroll", "en", false, [](const QString &dataDir, const QString &rootDir) {
            if (!seedInfoCatalog(dataDir, rootDir))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            // Put info-0 into many albums so the Albums row wraps and overflows a short drawer.
            for (int i = 0; i < 12; ++i) {
                const QString id = QString("info-alb-%1").arg(i, 2, 10, QChar('0'));
                db.upsertAlbum({"icloud", id, "PrimarySync", "album",
                                QString("Long Vacation Album Name %1").arg(i, 2, 10, QChar('0')),
                                "", i, true, "info-0", 1, 1782864000000LL - i * 1000});
                db.replaceAlbumAssets("icloud", id, {"info-0"});
            }
            return true;
        }));
        ui.window->resize(QSize(900, 480));
        QTRY_COMPARE(ui.window->size(), QSize(900, 480));
        ui.backend->info()->setPeekHoldMs(60 * 60 * 1000);

        auto *first = ui.visibleTile("icloud|info-0");
        QVERIFY(first);
        click(ui.window, first);
        QTRY_COMPARE(ui.backend->focusedIndex(), 0);
        QTest::keyClick(ui.window, Qt::Key_I);
        QTRY_VERIFY(named(ui.root, "infoPanel") && named(ui.root, "infoPanel")->isVisible());
        auto *drawer = named(ui.root, "infoPanel");
        QTRY_COMPARE(named(drawer, "infoTitle")->property("text").toString(), QString("Lisbon"));
        auto *scroll = named(drawer, "infoPanelScroll");
        QVERIFY(scroll);
        QTRY_VERIFY(scroll->property("contentHeight").toReal() > scroll->height() + 40.0);
        settle(ui.window);

        const QPointF at = scroll->mapToScene(QPointF(scroll->width() / 2, scroll->height() / 2));
        const auto y = [scroll] { return scroll->property("contentY").toReal(); };
        const qreal y0 = y();
        touchpadScroll(ui.window, at, -3, 20, 8);
        const qreal slowEnd = y();
        QVERIFY2(qAbs((slowEnd - y0) - 15.0) <= 2.0,
                 qPrintable(QStringLiteral("info panel 20 quarter-pixel steps moved %1 px, expected 15")
                                .arg(slowEnd - y0)));

        auto *scroller = scroll->findChild<QObject *>("infoPanelWheelScroller");
        QVERIFY(scroller);
        waylandWheel(ui.window, scroll, -1);
        QTRY_VERIFY(y() > slowEnd + 30.0);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        const qreal maxY = qMax<qreal>(0.0, scroll->property("contentHeight").toReal() - scroll->height());
        QVERIFY(y() >= 0.0 && y() <= maxY + 0.5);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void helpOverlayTouchpadAndWheelScroll() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("help-scroll", "en", false, seedMultiYearCatalog));
        ui.window->resize(QSize(900, 400));
        QTRY_COMPARE(ui.window->size(), QSize(900, 400));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QTRY_VERIFY(grid->property("contentHeight").toReal() > grid->height());
        settle(ui.window);
        const qreal initialGridY = grid->property("contentY").toReal();

        pressChar(ui.window, '?');
        auto *help = ui.window->findChild<QObject *>("help");
        QVERIFY(help);
        QTRY_VERIFY(help->property("opened").toBool());
        auto *scroll = ui.window->findChild<QQuickItem *>("helpScroll");
        QVERIFY(scroll);
        QTRY_VERIFY(scroll->property("contentHeight").toReal() > scroll->height() + 80.0);
        auto *scroller = scroll->findChild<QObject *>("helpWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        settle(ui.window);

        const QPointF at = scroll->mapToScene(QPointF(scroll->width() / 2, scroll->height() / 2));
        const auto y = [scroll] { return scroll->property("contentY").toReal(); };
        const qreal maxY = qMax<qreal>(0.0, scroll->property("contentHeight").toReal() - scroll->height());

        // Slow quarter-pixel touchpad swipe tracks unrounded angleDelta smoothly.
        const qreal y0 = y();
        touchpadScroll(ui.window, at, -3, 20, 8);
        const qreal slowEnd = y();
        QVERIFY2(qAbs((slowEnd - y0) - 15.0) <= 2.0,
                 qPrintable(QStringLiteral("help popup 20 quarter-pixel steps moved %1 px, expected 15")
                                .arg(slowEnd - y0)));

        // Mouse-wheel notch eases smoothly within bounds.
        waylandWheel(ui.window, scroll, -1);
        QTRY_VERIFY(y() > slowEnd + 30.0);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QVERIFY(y() >= 0.0 && y() <= maxY + 0.5);

        // Closing the popup mid-coast cancels coasting and keeps contentY put.
        scroll->setProperty("contentY", 0);
        touchpadScroll(ui.window, at, -120, 6, 8);
        QVERIFY(scroller->property("coasting").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        const qreal closedY = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - closedY) < 0.5, "help popup scrolled after closing");

        // Scrolling the popup never moves the photo grid behind it.
        QCOMPARE(grid->property("contentY").toReal(), initialGridY);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void wheelAfterNavigationKeepsJump_data() {
        QTest::addColumn<bool>("railJump");
        QTest::newRow("end-key") << false;
        QTest::newRow("timeline-rail") << true;
    }

    void wheelAfterNavigationKeepsJump() {
        QFETCH(bool, railJump);
        UiHarness ui;
        QVERIFY(ui.init("wheel-navigation", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        auto *march = railJump ? ui.scrollScrubberToMonth(2019, 3) : nullptr;
        QVERIFY(!railJump || march);
        const qreal start = grid->property("contentY").toReal();
        waylandWheel(ui.window, grid, -1);

        // Use QtTest's synchronous window-input primitives: its click helpers
        // process queued events, which could run a frame and hide this race.
        if (railJump) {
            const QPointF pos = march->mapToScene(QPointF(march->width() / 2, march->height() / 2));
            const QPointF global = ui.window->mapToGlobal(pos);
            qt_handleMouseEvent(ui.window, pos, global, Qt::LeftButton, Qt::LeftButton,
                                QEvent::MouseButtonPress, Qt::NoModifier, QTest::lastMouseTimestamp += 10);
            qt_handleMouseEvent(ui.window, pos, global, Qt::NoButton, Qt::LeftButton,
                                QEvent::MouseButtonRelease, Qt::NoModifier, QTest::lastMouseTimestamp += 10);
        } else {
            qt_handleKeyEvent(ui.window, QEvent::KeyPress, Qt::Key_End, Qt::NoModifier);
            qt_handleKeyEvent(ui.window, QEvent::KeyRelease, Qt::Key_End, Qt::NoModifier);
        }
        const qreal jumpedY = grid->property("contentY").toReal();
        QVERIFY(jumpedY > start + 10000);
        waylandWheel(ui.window, grid, -1);
        QTest::qWait(650);
        QVERIFY2(grid->property("contentY").toReal() >= jumpedY - 0.5,
                 qPrintable(QStringLiteral("Pending ease undid jump from %1 to %2")
                                .arg(jumpedY).arg(grid->property("contentY").toReal())));
        if (!railJump)
            ui.verifyTileRenderedColor("icloud|2018-01-5", isGreenPixel, "oldest asset after End");

        // Navigation still works after cancelling the old target.
        pressKey(ui.window, Qt::Key_Home);
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest asset after Home");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void openingViewerCancelsWheelEase() {
        UiHarness ui;
        QVERIFY(ui.init("wheel-viewer", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        pressKey(ui.window, Qt::Key_Home);
        const qreal start = grid->property("contentY").toReal();
        for (int i = 0; i < 6; ++i)
            waylandWheel(ui.window, grid, -1);
        QTRY_VERIFY(grid->property("contentY").toReal() > start);
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        QVERIFY(scroller);
        QVERIFY2(scroller->property("easing").toBool(), "the viewer must open mid-ease for this test to mean anything");
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(ui.backend->viewerOpen());
        QVERIFY(!grid->isVisible());
        QCOMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2026-12-0.png"));
        // The hidden grid may round contentY to a whole pixel once (#66); a continued
        // ease moves it by many pixels in 650 ms.
        const qreal openedY = grid->property("contentY").toReal();
        QTest::qWait(650);
        QVERIFY2(qAbs(grid->property("contentY").toReal() - openedY) < 1.0,
                 qPrintable(QStringLiteral("grid moved from %1 to %2 behind the viewer")
                                .arg(openedY).arg(grid->property("contentY").toReal())));

        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(grid->isVisible());
        QVERIFY2(qAbs(grid->property("contentY").toReal() - openedY) < 1.0,
                 qPrintable(QStringLiteral("grid moved from %1 to %2 while the viewer was open")
                                .arg(openedY).arg(grid->property("contentY").toReal())));
        waylandWheel(ui.window, grid, -1);
        QTRY_VERIFY(grid->property("contentY").toReal() > openedY);
        pressKey(ui.window, Qt::Key_Home);
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest asset after returning");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #49: a sustained wheel spin through photos with no thumbnail on disk asks for the rows
    // on screen at viewport priority as it goes, not only once the wheel stops (the 120 ms
    // timer used to restart on every frame of the ease). Requests stay throttled and cover
    // one screen each, the view at rest gets its own, and nothing runs once it is idle.
    void wheelSpinPrioritizesVisibleThumbnails() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString sidecar = recordingSidecar(ui.dir.path());
        QVERIFY(!sidecar.isEmpty());
        QVERIFY(ui.init("wheel-spin-priority", "en", false, seedUncachedICloudYears, sidecar, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        auto *timer = ui.window->findChild<QObject *>("viewportPrioTimer");
        QVERIFY(scroller && timer);
        QTRY_VERIFY(ui.visibleTile("icloud|2025-12-0"));
        const auto highFetches = [&](const QList<QJsonObject> &cmds) {
            return int(std::count_if(cmds.cbegin(), cmds.cend(), [](const QJsonObject &c) { return isThumbFetch(c, "high"); }));
        };
        QTRY_VERIFY(highFetches(recordedCommands(sidecar)) > 0); // the first screen
        QTRY_VERIFY(!timer->property("running").toBool());
        const int columns = ui.backend->rowModel()->columns();
        const qreal tile = ui.visibleTile("icloud|2025-12-0")->height();
        const int perScreen = (qCeil(grid->height() / tile) + 2) * columns;

        const int before = int(recordedCommands(sidecar).size());
        const qreal startY = grid->property("contentY").toReal();
        QElapsedTimer spin;
        spin.start();
        for (int i = 0; i < 40; ++i) {
            waylandWheel(ui.window, grid, -1, 40);
            QTest::qWait(40);
        }
        const qint64 spinMs = spin.elapsed();
        QVERIFY2(scroller->property("easing").toBool(), "the view must still be moving when the spin is measured");
        QVERIFY2(grid->property("contentY").toReal() - startY > 5 * grid->height(),
                 "the spin must cover several screens of uncached photos");
        const int duringEnd = int(recordedCommands(sidecar).size());
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QTRY_VERIFY(!timer->property("running").toBool());
        QTRY_VERIFY(!ui.backend->viewportLookupPending()); // the last viewport's lookup has been applied
        // The view at rest is prioritized.
        QTRY_VERIFY(highFetches(recordedCommands(sidecar).mid(duringEnd)) > 0);
        QList<QJsonObject> all = caughtUpCommands(ui.backend.get(), sidecar, "2025-12-0");
        QVERIFY(!all.isEmpty());
        const int settled = int(all.size());
        all.removeLast(); // the marker
        struct Counts { int high = 0, highIds = 0, maxHighIds = 0, normal = 0, cancels = 0, cancelIds = 0; };
        const auto count = [&](int from, int to) {
            Counts n;
            for (const QJsonObject &c : all.mid(from, to - from)) {
                const int ids = int(c.value("asset_ids").toArray().size());
                if (isThumbFetch(c, "high")) {
                    ++n.high;
                    n.highIds += ids;
                    n.maxHighIds = qMax(n.maxHighIds, ids);
                } else if (isThumbFetch(c, "normal")) {
                    ++n.normal;
                } else if (isThumbCancel(c)) {
                    ++n.cancels;
                    n.cancelIds += ids;
                }
            }
            return n;
        };
        const Counts during = count(before, duringEnd);
        const Counts total = count(before, int(all.size()));
        for (const auto &[label, n] : {std::pair{"while spinning", during}, std::pair{"spin to rest", total}})
            qInfo("%s (%lld ms spin): %d viewport requests (%d ids, at most %d), %d background requests, "
                  "%d cancels (%d ids)", label, spinMs, n.high, n.highIds, n.maxHighIds, n.normal, n.cancels, n.cancelIds);
        // Healthy: one every ~120 ms (about 13 here). Broken: none until the wheel stops, or
        // one per frame (~100).
        QVERIFY2(during.high >= 3, qPrintable(QStringLiteral("only %1 viewport requests during a %2 ms spin")
                                                  .arg(during.high).arg(spinMs)));
        QVERIFY2(during.high <= spinMs / 60 + 2, qPrintable(QStringLiteral("%1 viewport requests during a %2 ms spin")
                                                                .arg(during.high).arg(spinMs)));
        QVERIFY2(total.maxHighIds <= perScreen, qPrintable(QStringLiteral("a viewport request asked for %1 photos; "
                                                                          "a screen holds at most %2")
                                                               .arg(total.maxHighIds).arg(perScreen)));

        // The photos on screen at rest are what was asked for last.
        const auto last = std::find_if(all.crbegin(), all.crend(), [](const QJsonObject &c) { return isThumbFetch(c, "high"); });
        QSet<QString> asked;
        for (const QJsonValue &id : last->value("asset_ids").toArray())
            asked.insert(id.toString());
        int onScreen = 0;
        QStringList missed;
        findItem(grid, [&](QQuickItem *i) {
            const QString key = i->property("compositeKey").toString();
            if (key.startsWith("icloud|") && inViewport(i, grid)) {
                ++onScreen;
                if (!asked.contains(key.mid(7)))
                    missed << key;
            }
            return false;
        });
        QVERIFY2(missed.isEmpty(), qPrintable("on screen but not prioritized: " + missed.join(", ")));
        QVERIFY(onScreen >= columns);

        // Idle: no timer, no more commands.
        QTest::qWait(500);
        QStringList late;
        for (const QJsonObject &c : recordedCommands(sidecar).mid(settled))
            late << QString::fromUtf8(QJsonDocument(c).toJson(QJsonDocument::Compact));
        QVERIFY2(late.isEmpty(), qPrintable("commands sent while idle: " + late.join(", ")));
        QVERIFY(!timer->property("running").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineFocusStopsRailMotion_data() {
        QTest::addColumn<bool>("heatmap");
        QTest::addColumn<bool>("coast");
        for (bool heatmap : {false, true}) {
            for (bool coast : {false, true})
                QTest::newRow(qPrintable(QString(heatmap ? "heatmap-" : "ribbon-") + (coast ? "coast" : "wheel"))) << heatmap << coast;
        }
    }

    void timelineFocusStopsRailMotion() {
        QFETCH(bool, heatmap);
        QFETCH(bool, coast);
        if (!isOffscreenPlatform())
            QSKIP("Deterministic resize requires offscreen");
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 1.0;
        QVERIFY(ui.init("focus-stops-rail", "en", false, [](const QString &data, const QString &root) {
            return seedTimelineYearsCatalog(data, root, 1720);
        }));
        QTRY_COMPARE(ui.theme->property("touchpadScrollFactor").toDouble(), 1.0);
        ui.window->resize(QSize(900, 480));
        QTRY_COMPARE(ui.root->height(), qreal(480));
        if (heatmap)
            pressChar(ui.window, 'T');
        const QString prefix = heatmap ? "heatmap" : "timeline";
        auto *rail = named(ui.root, "scrubberRail");
        click(ui.window, named(rail, prefix + "Decade_1990"));
        QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
        auto *viewport = named(rail, prefix + "DecadesViewport");
        auto *target = named(rail, heatmap ? "heatmapYear_1995" : "timelineYear_1995");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(viewport && target && grid);
        QTRY_VERIFY(target->height() > 0);
        auto *scroller = viewport->findChild<QObject *>("decadeWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        const qreal gridY = grid->property("contentY").toReal();
        if (coast)
            touchpadScroll(ui.window, viewport->mapToScene(QPointF(viewport->width() / 2, viewport->height() / 2)), -48, 10, 8);
        else
            waylandWheel(ui.window, viewport, -1);
        QVERIFY(scroller->property(coast ? "coasting" : "easing").toBool());
        QVERIFY(viewport->boundingRect().contains(target->mapRectToItem(viewport, target->boundingRect())));
        target->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(target->hasActiveFocus());
        QVERIFY(!scroller->property("easing").toBool() && !scroller->property("coasting").toBool());
        QCoreApplication::processEvents();
        QVERIFY(viewport->boundingRect().contains(target->mapRectToItem(viewport, target->boundingRect())));
        QCOMPARE(grid->property("contentY").toReal(), gridY);
        ui.verifyTileRenderedColor("icloud|1999-10-0", isGreenPixel, "Rail keyboard focus does not move library");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void gridTouchpadPinchAndContinuousGranularityZoom() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        QVERIFY(ui.init("grid-pinch-granularity", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        auto *gridList = named(ui.root, "gridList");
        auto *hud = named(ui.root, "gridZoomHud");
        QVERIFY(gridArea && gridList && hud);

        // Jump to March 2019 (red fixture tiles) so we verify focal anchoring and rendered pixels.
        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_VERIFY(!gridList->property("moving").toBool());
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 before pinch");

        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        InputClock clock;
        QVERIFY(clock.drive(gridList->findChild<QObject *>("gridWheelScroller")));
        const int initialCols = gridArea->property("computedColumns").toInt();
        auto sendGesture = [&](Qt::NativeGestureType type, qreal value) {
            QNativeGestureEvent event(type, waylandSeatDevice(), 2, center, center, globalCenter, value, QPointF());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };

        // A jump made right after a touchpad scroll (the timeline, a key) is not stray
        // input: a pinch that follows must not roll the view back from it.
        {
            touchpadScroll(ui.window, center, -240, 2, 0);
            const qreal jumped = gridList->property("contentY").toReal() + 400.0;
            gridList->setProperty("contentY", jumped);
            sendGesture(Qt::BeginNativeGesture, 0);
            sendGesture(Qt::EndNativeGesture, 0);
            QVERIFY2(qAbs(gridList->property("contentY").toReal() - jumped) < 2.0,
                     "a pinch must not undo a jump made after the stray scroll");
            QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
            click(ui.window, march);
            QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
            QTRY_VERIFY(!gridList->property("moving").toBool());
            clock.advance(300); // past the stray-scroll window
        }
        const qreal preScrollY = gridList->property("contentY").toReal();

        // Simulate Wayland/libinput emitting two stray two-finger ScrollUpdate events right before
        // BeginNativeGesture: verify the stray scroll moves the list, and BeginNativeGesture alone
        // restores preScrollY before any scale-driven reflow happens.
        touchpadScroll(ui.window, center, -240, 2, 0);
        QVERIFY2(gridList->property("contentY").toReal() > preScrollY + 10.0,
                 "Stray pre-pinch scroll should move the list before pinch begins");

        sendGesture(Qt::BeginNativeGesture, 0);
        QTRY_VERIFY2(qAbs(gridList->property("contentY").toReal() - preScrollY) < 2.0,
                     "BeginNativeGesture must roll back stray pre-pinch touchpad scroll");

        // Monotonic positive-only pinch must never bounce backward (columns never increase).
        int prevCols = initialCols;
        for (int i = 0; i < 16; ++i) {
            sendGesture(Qt::ZoomNativeGesture, 0.03);
            const int curCols = gridArea->property("computedColumns").toInt();
            QVERIFY2(curCols <= prevCols,
                     qPrintable(QString("Non-monotonic pinch step %1: %2 -> %3").arg(i).arg(prevCols).arg(curCols)));
            prevCols = curCols;
        }
        sendGesture(Qt::EndNativeGesture, 0);
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() < initialCols);
        QTRY_VERIFY(qAbs(gridArea->property("visualScale").toReal() - 1.0) < 0.01);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 anchored after pinch in");
        // Transient HUD dismisses itself after pinch ends.
        QTRY_VERIFY_WITH_TIMEOUT(!gridArea->property("zoomHudVisible").toBool(), 3000);

        // Continuous pinch out past the densest tile limit crosses into Months, then Years!
        for (int burst = 0; burst < 6 && ui.backend->gridGranularity() == QString("days"); ++burst)
            touchpadPinch(ui.window, center, QList<qreal>(12, -0.05));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_VERIFY(named(ui.root, "monthsList") != nullptr && named(ui.root, "monthsList")->isVisible());

        // Pinch out again in Months crosses into Years.
        touchpadPinch(ui.window, center, QList<qreal>(10, -0.04));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        QTRY_VERIFY(named(ui.root, "yearsList") != nullptr && named(ui.root, "yearsList")->isVisible());

        // Responsive Years & Months sizing on wide window: Years switches to 2 columns,
        // preserves the requested second-column year (2019) as active, and keeps it across repacks.
        ui.window->resize(QSize(1500, 900));
        auto *compressed = named(ui.root, "compressedViewsLoader");
        QVERIFY(compressed);
        QTRY_VERIFY(compressed->property("item").value<QObject *>() != nullptr);
        QObject *compItem = compressed->property("item").value<QObject *>();
        QTRY_COMPARE(compItem->property("yearColumns").toInt(), 2);
        QVERIFY(compItem->property("yearCardHeight").toInt() >= 210);

        // 2019 sits in the second column of a 2-up year row (2026..2018 -> [2026,2025], [2024,2023], [2022,2021], [2020,2019]).
        QMetaObject::invokeMethod(compItem, "scrollToYear", Q_ARG(QVariant, 2019));
        QTRY_COMPARE(gridArea->property("activeYear").toInt(), 2019);

        // Resizing down to 1-column Years and back to 2-column preserves 2019 instead of jumping to the top.
        ui.window->resize(QSize(920, 740));
        QTRY_COMPARE(compItem->property("yearColumns").toInt(), 1);
        QTRY_COMPARE(gridArea->property("activeYear").toInt(), 2019);
        ui.window->resize(QSize(1500, 900));
        QTRY_COMPARE(compItem->property("yearColumns").toInt(), 2);
        QTRY_COMPARE(gridArea->property("activeYear").toInt(), 2019);

        // Scrolling by hand releases the pin: the active year follows the view again even
        // while 2019's row is still partly on screen.
        auto *yearsList = named(ui.root, "yearsList");
        QVERIFY(yearsList);
        // Let the repack's restore finish first: it scrolls to 2019 and pins it again.
        QTRY_COMPARE(compItem->property("syncedYearColumns").toInt(), 2);
        QTRY_VERIFY(!yearsList->property("moving").toBool());
        waylandWheel(ui.window, yearsList, 1);
        QTRY_VERIFY(!yearsList->property("moving").toBool() && compItem->property("pinnedActiveYear").toInt() == 0);
        // 2019 is a second-column year: only the pin makes it active.
        QTRY_VERIFY(gridArea->property("activeYear").toInt() != 2019);

        // Pinch back in from Years -> Months -> Days.
        const QPointF wideCenter = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        touchpadPinch(ui.window, wideCenter, QList<qreal>(10, 0.04));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_VERIFY(compItem->property("monthCardHeight").toInt() > 152);

        touchpadPinch(ui.window, wideCenter, QList<qreal>(10, 0.04));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QTRY_VERIFY(gridList->isVisible());
        QTRY_VERIFY(qAbs(gridArea->property("visualScale").toReal() - 1.0) < 0.01);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS(GestureUiTests)

#include "ui_tests_gestures.moc"
