// Click-through UI tests: timeline. Run with `chitra_ui_tests TimelineUiTests [testFunction...]`.
#include "searchcontroller.h"
#include "townnames.h"
#include "ui_test_support.h"

class TimelineUiTests : public UiTestBase {
    Q_OBJECT

private slots:
    // 13b. Scrolling down never flashes the newest year on the timeline rail. The rail
    //      follows the row at the top of the viewport; when that probe fell in the gap
    //      between two rows it used to fall back to row 0 (the newest year).
    void scrollingDownNeverFlashesNewestYear() {
        UiHarness ui;
        QVERIFY(ui.init("wheel-rail-flicker", "en", false, seedMultiYearCatalog));
        useDefaultWindowSize(ui.window);
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail);
        const struct { const char *list; const char *button; } views[] = {
            {"gridList", nullptr}, {"yearsList", "granularity_years"}, {"monthsList", "granularity_months"}};
        for (const auto &view : views) {
            if (view.button) {
                click(ui.window, named(ui.root, view.button));
                QTRY_VERIFY(named(ui.root, view.list) && named(ui.root, view.list)->isVisible());
            }
            auto *list = named(ui.root, view.list);
            QTRY_VERIFY(list->property("count").toInt() > 3);
            const qreal origin = list->property("originY").toReal();
            const qreal maxY = origin + list->property("contentHeight").toReal() - list->height();
            QVERIFY2(maxY - origin > 700, view.list);
            // A long jump lands on rows the view has not built yet; once it has, the rail
            // must show the year actually at the top (not keep the old one).
            list->setProperty("contentY", origin);
            QTRY_COMPARE(rail->property("activeYear").toInt(), 2026);
            int lastYear = rail->property("activeYear").toInt();
            for (int dy = 1; dy < 700; ++dy) {
                list->setProperty("contentY", origin + dy);
                const int year = rail->property("activeYear").toInt();
                QVERIFY2(year <= lastYear,
                         qPrintable(QStringLiteral("%1 at contentY %2: rail jumped from %3 back to %4")
                                        .arg(view.list).arg(origin + dy).arg(lastYear).arg(year)));
                lastYear = year;
            }
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Sparse tail years share one viewport: selecting its last tiles must update the
    // rail even when ListView.Contain cannot move their rows to the viewport top.
    void timelineFollowsSelectedTailPhoto_data() {
        QTest::addColumn<QString>("granularity");
        QTest::addColumn<QString>("view");
        for (const QString &view : {QString("all"), QString("album"), QString("videos"), QString("favorites")}) {
            for (const QString &granularity : {QString("days"), QString("all")})
                QTest::newRow(qPrintable(view + "-" + granularity)) << granularity << view;
        }
    }

    void timelineFollowsSelectedTailPhoto() {
        QFETCH(QString, granularity);
        QFETCH(QString, view);
        UiHarness ui;
        auto seed = [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "DELETE FROM assets WHERE local_day < 20210101 "
                                        "AND asset_id NOT IN ('2020-01-0', '2019-03-0', '2018-01-0');"
                                        "UPDATE assets SET is_favorite = 1, media_kinds = "
                                            + QByteArray::number(chitra::MediaVideo) + ";"
                                        "UPDATE masters SET item_type = 'video';" // cached posters stay available
                                        "INSERT INTO albums (source_id, album_id, kind, title, sort_ascending, item_count) "
                                        "VALUES ('icloud', 'tail', 'album', 'Sparse years', 0, (SELECT COUNT(*) FROM assets));"
                                        "INSERT INTO album_assets (source_id, album_id, asset_id) "
                                        "SELECT source_id, 'tail', asset_id FROM assets;");
        };
        QVERIFY(ui.init("timeline-tail-selection-" + view + "-" + granularity, "en", false, seed));
        // Every view here holds the same photos, and the view's name changes before its photos
        // arrive: wait for them, or they land after End and take the grid back to the top.
        QSignalSpy loaded(ui.backend->rowModel(), &QAbstractItemModel::modelReset);
        if (view == "album") {
            ui.backend->openAlbum("icloud", "tail");
            QTRY_COMPARE(ui.backend->activeAlbumId(), QString("tail"));
        } else {
            ui.backend->setView(view);
        }
        QTRY_COMPARE(ui.backend->activeView(), view);
        if (view != "all") // the view at startup, already loaded
            QTRY_VERIFY(!loaded.isEmpty());
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        pressChar(ui.window, granularity == "days" ? '3' : '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), granularity);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        settle(ui.window);
        auto *grid = named(ui.root, "gridList");
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(grid && rail);
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(ui.visibleTile("icloud|2018-01-0"));
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0"));
        for (const auto &key : {QString("icloud|2019-03-0"), QString("icloud|2018-01-0")}) {
            click(ui.window, ui.visibleTile(key));
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), key);
            ui.verifyTileRenderedColor(key, key.contains("2019") ? isRedPixel : isGreenPixel,
                                       "selected sparse tail photo");
            QTRY_COMPARE(rail->property("activeYear").toInt(), key.mid(7, 4).toInt());
            QTRY_COMPARE(rail->property("activeMonth").toInt(), key.mid(12, 2).toInt());
        }
        // Keyboard focus can change without scrolling at the bottom as well.
        pressKey(ui.window, Qt::Key_Left);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-0"));
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2019);
        QTRY_COMPARE(rail->property("activeMonth").toInt(), 3);
        auto *area = named(ui.root, "gridArea");
        auto *scroller = ui.window->findChild<QObject *>("gridWheelScroller");
        QVERIFY(scroller);
        for (const bool keyboardSelection : {true, false}) {
            const qreal before = grid->property("contentY").toReal();
            // Short high-resolution steps leave the last dense row hit-testable.
            wheel(ui.window, grid, 12);
            QTRY_VERIFY(grid->property("contentY").toReal() < before);
            // WheelScroller animates contentY itself: ListView.moving stays false.
            QTRY_VERIFY(!scroller->property("easing").toBool());
            QTRY_VERIFY(!scroller->property("coasting").toBool());
            QTRY_VERIFY(!grid->property("moving").toBool());
            QTRY_VERIFY(rail->property("activeYear").toInt() > 2019);
            QVERIFY(ui.visibleTile("icloud|2019-03-0"));
            // Neither path changes focus, so no focusChanged signal is emitted.
            if (keyboardSelection)
                pressChar(ui.window, 'X');
            else
                click(ui.window, ui.visibleTile("icloud|2019-03-0"), Qt::ControlModifier);
            QTRY_COMPARE(rail->property("activeYear").toInt(), 2019);
            QVERIFY(ui.backend->isSelected(ui.backend->focusedIndex()));
            if (keyboardSelection)
                pressChar(ui.window, 'X'); // clear the selection for the mouse path
        }
        // Go to date lands on 2018 in the same final screen: the rail shows 2018 too.
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        typeText(ui.window, "2018-01-01");
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2018-01-0"));
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2018);
        QCOMPARE(rail->property("activeMonth").toInt(), 1);
        pressKey(ui.window, Qt::Key_Home);
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest photo after selection and scroll");
        QTRY_COMPARE(area->property("activeYear").toInt(), 2026);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #343: the rail shows a selected photo's year when it differs from the viewport top's. A
    // catalog refresh that moves nothing keeps it; scrolling still hands the rail back to the
    // viewport, and a refresh after that doesn't bring the selection's year back.
    void timelineKeepsSelectedYearAcrossCatalogRefresh_data() {
        QTest::addColumn<QString>("granularity");
        QTest::newRow("days") << QString("days");
        QTest::newRow("all") << QString("all");
    }

    void timelineKeepsSelectedYearAcrossCatalogRefresh() {
        QFETCH(QString, granularity);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        // Three sparse old years under five full ones: the last screen holds several years.
        QVERIFY(ui.init("timeline-refresh-selection-" + granularity, "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "DELETE FROM assets WHERE local_day < 20210101 "
                                        "AND asset_id NOT IN ('2020-01-0', '2019-03-0', '2018-01-0');");
        }, catalogBatchSidecar(ui.dir.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        pressChar(ui.window, granularity == "days" ? '3' : '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), granularity);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        settle(ui.window);
        auto *grid = named(ui.root, "gridList");
        auto *rail = named(ui.root, "scrubberRail");
        auto *scroller = ui.window->findChild<QObject *>("gridWheelScroller");
        QVERIFY(grid && rail && scroller);
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0"));
        const QString key = "icloud|2019-03-0";
        click(ui.window, ui.visibleTile(key));
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), key);
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2019);
        QTRY_COMPARE(rail->property("activeMonth").toInt(), 3);

        const auto refresh = [&] {
            QVERIFY(QMetaObject::invokeMethod(ui.backend.get(), "catalogUpdated"));
            settle(ui.window);
        };
        const qreal restingY = grid->property("contentY").toReal();
        refresh();
        QCOMPARE(grid->property("contentY").toReal(), restingY);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), key);
        ui.verifyTileRenderedColor(key, isRedPixel, "selected photo after the refresh");
        QCOMPARE(rail->property("activeYear").toInt(), 2019);
        QCOMPARE(rail->property("activeMonth").toInt(), 3);

        // A photo arrives between the top of the view and the selected one. The row count changes
        // before the focus index follows its photo, and the selected year still stands.
        const QString dataDir = ui.dir.filePath("data");
        const int loadedBefore = ui.backend->rowModel()->loadedCount();
        const int focusedBefore = ui.backend->focusedIndex();
        QVERIFY(addNewestPhoto(dataDir, "inserted", 16, 3000));
        QVERIFY(execCatalog(dataDir, "UPDATE assets SET local_day = 20200616, capture_epoch_ms = 1592308800000 "
                                    "WHERE asset_id = 'inserted';"));
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->rowModel()->loadedCount(), loadedBefore + 1);
        QTRY_COMPARE(ui.backend->focusedIndex(), focusedBefore + 1);
        settle(ui.window);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), key);
        QCOMPARE(grid->property("contentY").toReal(), restingY);
        QCOMPARE(rail->property("activeYear").toInt(), 2019);
        QCOMPARE(rail->property("activeMonth").toInt(), 3);

        // A scroll hands the rail back to the viewport, and a refresh leaves it there.
        wheel(ui.window, grid, 12);
        QTRY_VERIFY(grid->property("contentY").toReal() < restingY);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QTRY_VERIFY(rail->property("activeYear").toInt() > 2019);
        const int viewportYear = rail->property("activeYear").toInt();
        QVERIFY(ui.visibleTile(key)); // still on screen, and still the focused photo
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), key);
        refresh();
        QCOMPARE(rail->property("activeYear").toInt(), viewportYear);

        // Selected again, and then gone from iCloud: focus lands on a neighbour nobody chose,
        // and the rail goes back to the viewport's year, not to that neighbour's.
        click(ui.window, ui.visibleTile(key));
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2019);
        const int loaded = ui.backend->rowModel()->loadedCount();
        QVERIFY(execCatalog(dataDir, "UPDATE assets SET is_deleted = 1 WHERE asset_id = '2019-03-0';"));
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->rowModel()->loadedCount(), loaded - 1);
        settle(ui.window);
        const QString neighbour = ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex());
        QVERIFY2(neighbour == "icloud|2020-01-0" || neighbour == "icloud|2018-01-0", qPrintable(neighbour));
        QVERIFY2(rail->property("activeYear").toInt() >= 2021, qPrintable(rail->property("activeYear").toString()));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineKeepsViewportYearAcrossFocusIndexRemap() {
        UiHarness ui;
        QVERIFY(ui.init("timeline-index-remap", "en", false, seedMultiYearCatalog,
                        catalogBatchSidecar(ui.dir.path()), true));
        QTRY_COMPARE(ui.backend->rowModel()->loadedCount(), 648);
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *grid = named(ui.root, "gridList");
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(grid && rail);
        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0"));
        click(ui.window, ui.visibleTile("icloud|2019-03-0"));
        const int focused = ui.backend->focusedIndex();
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(focused), QString("icloud|2019-03-0"));

        // Set up a newer viewport without changing the selected photo, then scroll it.
        const int row = ui.backend->rowModel()->firstRowForYearMonth(2024, 3);
        QVERIFY(QMetaObject::invokeMethod(grid, "positionViewAtIndex", Q_ARG(int, row), Q_ARG(int, 0)));
        QTRY_VERIFY(ui.visibleTile("icloud|2024-03-0"));
        wheel(ui.window, grid, 12);
        auto *scroller = ui.window->findChild<QObject *>("gridWheelScroller");
        QVERIFY(scroller);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2024);
        QVERIFY(!ui.visibleTile("icloud|2019-03-0"));
        ui.verifyTileRenderedColor("icloud|2024-03-0", isGreenPixel, "viewport before index remap");

        const QString dataDir = ui.dir.filePath("data");
        QVERIFY(addNewestPhoto(dataDir, "inserted", 16, 3000));
        QVERIFY(execCatalog(dataDir, "UPDATE assets SET local_day = 20200616, capture_epoch_ms = 1592308800000 "
                                    "WHERE asset_id = 'inserted';"));
        QVector<int> yearsDuringRemap;
        QObject observer;
        connect(ui.backend.get(), &chitra::Backend::focusChanged, &observer, [&] {
            yearsDuringRemap.push_back(rail->property("activeYear").toInt());
        });
        QSignalSpy remapped(ui.backend.get(), &chitra::Backend::focusChanged);
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->rowModel()->loadedCount(), 649);
        QTRY_COMPARE(ui.backend->focusedIndex(), focused + 1);
        QVERIFY(!remapped.isEmpty());
        for (const int year : yearsDuringRemap)
            QCOMPARE(year, 2024);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-0"));
        ui.verifyTileRenderedColor("icloud|2024-03-0", isGreenPixel, "viewport after index remap");
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2024);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 14. All-in-one-page timeline: Fisheye fits all years without scrolling, toggling to
    //     2D Heatmap gives direct 1-click access to March 2019 (verified by red pixels),
    //     Auto-Peek shrinks resting width, and the style persists in settings.ini.
    void timelineToggleHeatmapAndPersistence() {
        UiHarness ui;
        QVERIFY(ui.init("timeline-heatmap", "en", false, seedMultiYearCatalog));
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail && rail->isVisible());

        // Every year from 2026 down to 2018 is already visible on one page with zero rail scroll.
        QVERIFY(inViewport(named(rail, "timelineYear_2026"), rail));
        QVERIFY(inViewport(named(rail, "timelineYear_2018"), rail));
        QCOMPARE(ui.backend->timelineStyle(), QString("fisheye"));

        // Click the inline toggle button to switch to 2D Heatmap Matrix.
        click(ui.window, named(rail, "timelineStyleToggle"));
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("heatmap"));
        QTRY_VERIFY(named(rail, "heatmapMonth_2019_3") != nullptr);
        QTRY_VERIFY(inViewport(named(rail, "heatmapMonth_2019_3"), rail));

        // Direct 1-click on March 2019 cell jumps straight to March 2019 and paints red tile pixels.
        click(ui.window, named(rail, "heatmapMonth_2019_3"));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "Heatmap 1-click March 2019 red");
        QVERIFY(ui.snapshot("heatmap-2019-03"));

        // Toggle Auto-Peek shrinks the resting rail width without warnings.
        click(ui.window, named(rail, "heatmapPinToggle"));
        QTRY_VERIFY(!ui.backend->heatmapPinned());
        QTRY_VERIFY(rail->width() < 70);

        // Keyboard shortcut T toggles back to Fisheye and back to Heatmap.
        pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("fisheye"));
        pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("heatmap"));

        // Verify persistence in settings.ini.
        const auto saved = [&ui](const char *key) {
            return QSettings(ui.dir.filePath("data/settings.ini"), QSettings::IniFormat).value(QLatin1String(key)).toString();
        };
        QTRY_COMPARE(saved("ui/timeline_style"), QString("heatmap"));
        QTRY_COMPARE(saved("ui/heatmap_pinned"), QString("false"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The date beside a month stays after a click on it, for as long as the pointer is there.
    void aClickedMonthKeepsItsDate_data() {
        QTest::addColumn<QString>("style");
        QTest::newRow("fisheye") << "fisheye";
        QTest::newRow("heatmap") << "heatmap";
    }
    void aClickedMonthKeepsItsDate() {
        QFETCH(QString, style);
        UiHarness ui;
        QVERIFY(ui.init("clicked-month-" + style, "en", false, seedMultiYearCatalog));
        if (style == "heatmap")
            pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), style);
        auto *rail = named(ui.root, "scrubberRail");
        QTRY_VERIFY(ui.scrollScrubberToMonth(2025, 6));
        settle(ui.window);
        const QPoint at = sceneRect(ui.findMonthDelegate(2025, 6)).center().toPoint();
        QTest::mouseMove(ui.window, at - QPoint(1, 0));
        QTest::mouseMove(ui.window, at);
        QTRY_VERIFY(rail->property("calloutVisible").toBool());
        QSignalSpy shown(rail, SIGNAL(calloutVisibleChanged()));
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2025);
        QTRY_VERIFY(!rail->property("dragging").toBool());
        settle(ui.window);
        QVERIFY(rail->property("calloutVisible").toBool());
        QCOMPARE(shown.count(), 0);
    }

    // 14b. Hovering the fisheye rail of a library that spans only a few years must not
    //      flicker. Each year's band was taller than the expanded height, so expanding the
    //      hovered year shrank it out from under a still cursor; the neighbour then expanded,
    //      which moved the first year back under the cursor, and so on every frame.
    void fisheyeHoverIsStableWithFewYears() {
        UiHarness ui;
        QVERIFY(ui.init("fisheye-few-years", "en", false, seedFewYearsCatalog));
        ui.window->resize(QSize(1120, 1300));
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail && rail->isVisible());
        QCOMPARE(ui.backend->timelineStyle(), QString("fisheye"));
        const int years[] = {2025, 2024, 2023};
        for (int year : years)
            QTRY_VERIFY(named(rail, QStringLiteral("timelineYear_%1").arg(year)));
        auto *top = named(rail, "timelineYear_2025");
        QTRY_VERIFY(top->height() > 300); // the regime the bug needs: bands taller than 204 px

        auto bandRect = [&](int year) {
            auto *band = named(rail, QStringLiteral("timelineYear_%1").arg(year));
            return QRectF(band->mapToScene(QPointF(0, 0)), QSizeF(band->width(), band->height()));
        };
        // Probe the top, middle and bottom of every year band as laid out at rest, letting the
        // cursor rest at each: the expanded year must be the one under the cursor, and must
        // stay put while the cursor does not move.
        QList<QPoint> probes;
        for (int year : years) {
            const QRectF band = bandRect(year);
            for (qreal f : {0.05, 0.5, 0.95})
                probes << QPoint(qRound(band.center().x()), qRound(band.top() + f * band.height()));
        }
        for (const QPoint &pos : probes) {
            QTest::mouseMove(ui.window, pos);
            QTRY_VERIFY(rail->property("expandedYear").toInt() > 0);
            QTest::qWait(30);
            const int expanded = rail->property("expandedYear").toInt();
            QSignalSpy changes(rail, SIGNAL(expandedYearChanged()));
            QTest::qWait(120);
            QVERIFY2(changes.isEmpty(),
                     qPrintable(QStringLiteral("cursor at y=%1: expanded year flipped %2 times (from %3)")
                                    .arg(pos.y()).arg(changes.count()).arg(expanded)));
            for (int year : years) {
                if (year != expanded && bandRect(year).contains(QPointF(pos)))
                    QFAIL(qPrintable(QStringLiteral("cursor at y=%1 is over %2 but %3 is expanded")
                                         .arg(pos.y()).arg(year).arg(expanded)));
            }
        }
        QVERIFY(ui.snapshot("expanded"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 14c. Smart Hybrid decade collapse: when many populated years (1972..2026) compete for
    //      rail height, the active decade stays unpacked for direct year/month access while
    //      inactive decades collapse into compact decade bands. Clicking a collapsed decade
    //      jumps there and unpacks it in both Ribbon and Heatmap modes, with zero overflow
    //      even when expanded or resized to a short tiled window.
    void timelineCollapsesToDecadesWhenManyYears() {
        UiHarness ui;
        QVERIFY(ui.init("timeline-many-years", "en", false, seedManyYearsCatalog));
        if (isOffscreenPlatform())
            ui.window->resize(QSize(1120, 740));
        settle(ui.window);

        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail && rail->isVisible());
        QTRY_VERIFY(rail->property("decadeCollapsed").toBool());
        QCOMPARE(rail->property("activeDecade").toInt(), 2020);
        settle(ui.window);

        auto verifyFitsInsideRail = [&](QQuickItem *item, const char *desc) {
            QVERIFY2(item != nullptr && inViewport(item, rail), desc);
            const QPointF topLeft = item->mapToItem(rail, QPointF(0, 0));
            const QPointF bottomRight = item->mapToItem(rail, QPointF(item->width(), item->height()));
            QVERIFY2(topLeft.y() >= -0.5 && bottomRight.y() <= rail->height() + 0.5,
                     qPrintable(QStringLiteral("%1 clipped outside rail [%2..%3] vs rail height %4")
                                    .arg(desc).arg(topLeft.y()).arg(bottomRight.y()).arg(rail->height())));
        };

        auto verifyBalancedCollapsedDecades = [&](const QString &prefix, std::initializer_list<int> decades) {
            qreal minH = 1e9, maxH = 0;
            for (int dec : decades) {
                auto *item = named(rail, prefix + QString::number(dec));
                QVERIFY2(item, qPrintable(prefix + QString::number(dec)));
                verifyFitsInsideRail(item, qPrintable(prefix + QString::number(dec)));
                minH = std::min(minH, item->height());
                maxH = std::max(maxH, item->height());
            }
            QVERIFY2(maxH - minH <= 4.0,
                     qPrintable(QStringLiteral("%1 collapsed decade heights unbalanced: min=%2 max=%3")
                                    .arg(prefix).arg(minH).arg(maxH)));
        };

        // Recent decade (2020s) is immediately unpacked; older decades are collapsed pills.
        verifyFitsInsideRail(named(rail, "timelineYear_2026"), "2026 unpacked");
        verifyFitsInsideRail(named(rail, "timelineYear_2025"), "2025 unpacked");
        verifyFitsInsideRail(named(rail, "timelineYear_2020"), "2020 unpacked");
        verifyBalancedCollapsedDecades("timelineDecade_", {2010, 2000, 1990, 1980, 1970, 1960, 1950});
        QVERIFY(ui.snapshot("many-years-ribbon-2020s"));

        // Direct hover/jump into a recent year's month (July 2025 -> blue pixels) without
        // clipping the bottom-most collapsed decade.
        auto *july2025 = ui.scrollScrubberToMonth(2025, 7);
        QVERIFY(july2025 != nullptr);
        settle(ui.window);
        verifyFitsInsideRail(named(rail, "timelineDecade_1950"), "1950s still inside rail with 2025 expanded");
        click(ui.window, july2025);
        ui.verifyTileRenderedColor("icloud|2025-07-0", isBluePixel, "Ribbon July 2025 blue");

        // Clicking a sparse oldest decade (1950s, only 1 photo -> shorter than 1 viewport)
        // must keep 1950s unpacked even when the grid clamps at the bottom, until user scrolls.
        auto *dec1950 = named(rail, "timelineDecade_1950");
        QVERIFY(dec1950 && inViewport(dec1950, rail));
        click(ui.window, dec1950);
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1950);
        QTRY_VERIFY(named(rail, "timelineYear_1954") && inViewport(named(rail, "timelineYear_1954"), rail));
        QTest::qWait(50);
        settle(ui.window);
        QCOMPARE(rail->property("activeDecade").toInt(), 1950);
        QVERIFY(inViewport(named(rail, "timelineYear_1954"), rail));

        // Subsequent user wheel scroll up moves away from the clamped bottom and follows the grid again.
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        for (int i = 0; i < 6 && rail->property("activeDecade").toInt() == 1950; ++i) {
            wheel(ui.window, grid, 360);
            QTest::qWait(30);
        }
        QTRY_VERIFY(rail->property("activeDecade").toInt() != 1950);

        // Clicking a collapsed decade (1990s) jumps to the 1990s, collapses 2020s, and unpacks 1990s.
        auto *dec1990 = named(rail, "timelineDecade_1990");
        QVERIFY(dec1990 && inViewport(dec1990, rail));
        click(ui.window, dec1990);
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        QTRY_VERIFY(named(rail, "timelineDecade_2020") && inViewport(named(rail, "timelineDecade_2020"), rail));
        QTRY_VERIFY(named(rail, "timelineYear_1994") && inViewport(named(rail, "timelineYear_1994"), rail));
        settle(ui.window);
        verifyBalancedCollapsedDecades("timelineDecade_", {2020, 2010, 2000, 1980, 1970, 1960, 1950});
        QVERIFY(ui.snapshot("many-years-ribbon-1990s"));

        // Hovering unpacked 1994 and clicking June 1994 paints red pixels.
        auto *june1994 = ui.scrollScrubberToMonth(1994, 6);
        QVERIFY(june1994 != nullptr);
        click(ui.window, june1994);
        ui.verifyTileRenderedColor("icloud|1994-06-0", isRedPixel, "Ribbon June 1994 red");

        // Keyboard activation on a collapsed Ribbon decade unpacks it and transfers focus inside.
        auto *dec1980 = named(rail, "timelineDecade_1980");
        QVERIFY(dec1980 && dec1980->property("activeFocusOnTab").toBool());
        dec1980->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(dec1980->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1980);
        QTRY_VERIFY(named(rail, "timelineDecadeHeader_1980") && named(rail, "timelineDecadeHeader_1980")->hasActiveFocus());

        // Switch to 2D Heatmap (T): active 1980s stays unpacked, other decades collapse to heatmapDecade_*.
        pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("heatmap"));
        QTRY_VERIFY(named(rail, "heatmapDecade_1970") && inViewport(named(rail, "heatmapDecade_1970"), rail));
        QTRY_VERIFY(named(rail, "heatmapDecade_2020") && inViewport(named(rail, "heatmapDecade_2020"), rail));

        // Keyboard Space activation on a collapsed Heatmap decade unpacks it and transfers focus inside.
        auto *hmDec2000 = named(rail, "heatmapDecade_2000");
        QVERIFY(hmDec2000 && hmDec2000->property("activeFocusOnTab").toBool());
        hmDec2000->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(hmDec2000->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 2000);
        QTRY_VERIFY(named(rail, "heatmapDecadeHeader_2000") && named(rail, "heatmapDecadeHeader_2000")->hasActiveFocus());

        // Click 1970s in Heatmap -> unpacks 1970s -> 1-click Sept 1975 paints purple pixels.
        click(ui.window, named(rail, "heatmapDecade_1970"));
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1970);
        QTRY_VERIFY(named(rail, "heatmapMonth_1975_9") && inViewport(named(rail, "heatmapMonth_1975_9"), rail));
        click(ui.window, named(rail, "heatmapMonth_1975_9"));
        auto isPurplePixel = [](const QColor &c) { return c.red() > 110 && c.blue() > 150 && c.green() < 80; };
        ui.verifyTileRenderedColor("icloud|1975-09-0", isPurplePixel, "Heatmap Sept 1975 purple");
        settle(ui.window);
        verifyBalancedCollapsedDecades("heatmapDecade_", {2020, 2010, 2000, 1990, 1980, 1960, 1950});
        QVERIFY(ui.snapshot("many-years-heatmap-1970s"));

        // Switch back to Ribbon, focus 1990s (10 active years + 7 collapsed decades), shrink to
        // a short tiled window (900x480): keep year navigation when readable months cannot fit.
        // A slightly taller window exposes first/last months without clipping surrounding decades.
        pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("fisheye"));
        click(ui.window, named(rail, "timelineDecade_1990"));
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        if (isOffscreenPlatform()) {
            ui.window->resize(QSize(900, 480));
            QTRY_COMPARE(ui.root->width(), qreal(900));
            QTRY_COMPARE(ui.root->height(), qreal(480));
            settle(ui.window);
            auto *shortYear = named(rail, "timelineYear_1994");
            QVERIFY(shortYear);
            click(ui.window, shortYear);
            ui.verifyTileRenderedColor("icloud|1994-12-0", isGreenPixel, "Short rail retains year navigation");
            // The pinned font needs 190 px for months; the host needs 166. Give the
            // positive expansion case room for either instead of assuming 520 px fits.
            const int expandedWindowHeight = 480 + qCeil(rail->property("minimumExpandedYearHeight").toReal());
            ui.window->resize(QSize(900, expandedWindowHeight));
            QTRY_COMPARE(ui.root->height(), qreal(expandedWindowHeight));
            auto *dec1994 = ui.scrollScrubberToMonth(1994, 12);
            QVERIFY(dec1994 != nullptr);
            settle(ui.window);
            auto *jan1994 = named(rail, "timelineMonth_1994_1");
            auto *band1994 = named(rail, "timelineYear_1994");
            QVERIFY(jan1994 && band1994);
            verifyFitsInsideRail(dec1994, "Dec 1994 fits in the taller window");
            verifyFitsInsideRail(jan1994, "Jan 1994 fits in the taller window");
            QVERIFY(inViewport(dec1994, band1994));
            QVERIFY(inViewport(jan1994, band1994));
            verifyFitsInsideRail(named(rail, "timelineDecade_2020"), "2020s fits in the taller window with 1994 expanded");
            verifyFitsInsideRail(named(rail, "timelineDecade_1950"), "1950s fits in the taller window with 1994 expanded");
            click(ui.window, dec1994);
            QTRY_COMPARE(rail->property("activeMonth").toInt(), 12);
            ui.verifyTileRenderedColor("icloud|1994-12-0", isGreenPixel, "Short rail December 1994");
            click(ui.window, jan1994);
            QTRY_COMPARE(rail->property("activeMonth").toInt(), 1);
            ui.verifyTileRenderedColor("icloud|1994-01-0", isGreenPixel, "Short rail January 1994");
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineDecadeFocusFollowsVisibleControls_data() {
        QTest::addColumn<bool>("heatmap");
        QTest::addColumn<bool>("accessible");
        QTest::newRow("ribbon-scroll") << false << false;
        QTest::newRow("heatmap-scroll") << true << false;
        QTest::newRow("ribbon-accessible") << false << true;
        QTest::newRow("heatmap-accessible") << true << true;
    }

    void timelineDecadeFocusFollowsVisibleControls() {
        QFETCH(bool, heatmap);
        QFETCH(bool, accessible);
        UiHarness ui;
        QVERIFY(ui.init("decade-focus", "en", false, seedManyYearsCatalog));
        if (heatmap)
            pressChar(ui.window, 'T');
        const QString prefix = heatmap ? "heatmap" : "timeline";
        auto *rail = named(ui.root, "scrubberRail");
        auto *band = named(rail, prefix + "Decade_1990");
        QVERIFY(band && inViewport(band, rail));
        if (accessible) {
            QVERIFY(!band->hasActiveFocus());
            auto *iface = QAccessible::queryAccessibleInterface(band);
            QVERIFY(iface && iface->actionInterface());
            iface->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
        } else {
            band->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Return);
        }
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        auto *header = named(rail, prefix + "DecadeHeader_1990");
        QVERIFY(header);
        QTRY_VERIFY(header->hasActiveFocus());
        QVERIFY(!ui.backend->viewerOpen());
        if (!accessible) {
            auto *grid = named(ui.root, "gridList");
            QVERIFY(grid);
            for (int i = 0; i < 24 && rail->property("activeDecade").toInt() == 1990; ++i) {
                wheel(ui.window, grid, 360);
                QTest::qWait(30);
            }
            QTRY_VERIFY(rail->property("activeDecade").toInt() != 1990);
            settle(ui.window);
            QVERIFY(band->isVisible());
            // Focus handoff uses Qt.callLater; polish alone does not drain that queue.
            QTRY_VERIFY(band->hasActiveFocus());
            QVERIFY(!header->hasActiveFocus());
            pressKey(ui.window, Qt::Key_Return);
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
            QTRY_VERIFY(header->hasActiveFocus());
            // Switching styles destroys the header: return focus to the grid so Return works.
            pressChar(ui.window, 'T');
            QTRY_VERIFY(ui.hasVisibleLibraryFocus());
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(ui.backend->viewerOpen());
            ui.backend->closeViewer();

        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineSelectionLifecycle_data() {
        QTest::addColumn<bool>("heatmap");
        QTest::addColumn<QString>("transition");
        for (bool heatmap : {false, true}) {
            for (const char *transition : {"key-year", "key-month", "history-year", "history-month",
                                          "count", "wheel", "boundary-month", "boundary-direct", "bracket-clamp", "bracket-pending",
                                          "key-pending", "insert-year", "insert-month",
                                          "wheel-years", "wheel-months",
                                          "drag-years", "drag-months", "mouse-focus", "scroll-focus", "view"}) {
                const QByteArray name = QByteArray(heatmap ? "heatmap-" : "ribbon-") + transition;
                QTest::newRow(name.constData()) << heatmap << QString::fromLatin1(transition);
            }
        }
    }

    void timelineSelectionLifecycle() {
        QFETCH(bool, heatmap);
        QFETCH(QString, transition);
        UiHarness ui;
        if (transition.startsWith("insert-")) {
            // A connected sidecar lets a refresh pick up the row inserted below.
            QVERIFY(ui.init("timeline-selection-lifecycle", "en", false, seedManyYearsCatalog,
                            catalogBatchSidecar(ui.dir.path()), true));
            QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        } else {
            QVERIFY(ui.init("timeline-selection-lifecycle", "en", false, seedManyYearsCatalog));
        }
        const QString view = transition.endsWith("-years") ? "years"
                           : transition.endsWith("-months") ? "months" : "days";
        if (view != "days") {
            click(ui.window, named(ui.root, "granularity_" + view));
            QTRY_VERIFY(named(ui.root, view + "List") && named(ui.root, view + "List")->isVisible());
        }
        if (heatmap)
            pressChar(ui.window, 'T');
        auto *rail = named(ui.root, "scrubberRail");
        auto *gridArea = named(ui.root, "gridArea");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(rail && gridArea && grid);
        const QString prefix = heatmap ? "heatmap" : "timeline";
        if (transition.startsWith("insert-")) {
            // A real insertion changes the row count before catalogUpdated arrives.
            if (transition == "insert-month") {
                QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
                QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYearMonth", Q_ARG(QVariant, 1954),
                                                  Q_ARG(QVariant, 5), Q_ARG(QVariant, QString())));
            } else {
                click(ui.window, named(rail, prefix + "Decade_1950"));
            }
            QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
            QCOMPARE(rail->property("selectedDecade").toInt(), 1950);
            const int loaded = ui.backend->rowModel()->loadedCount();
            QVERIFY(addNewestPhoto(ui.dir.filePath("data"), "inserted", 16, 3000));
            ui.backend->refreshNow();
            QTRY_COMPARE(ui.backend->rowModel()->loadedCount(), loaded + 1);
            settle(ui.window);
            QCoreApplication::processEvents();
            QCOMPARE(rail->property("selectedDecade").toInt(), 1950);
            QCOMPARE(rail->property("activeDecade").toInt(), 1950);
            ui.verifyTileRenderedColor("icloud|1954-05-0", isGreenPixel, "Insertion retains sparse target");
        } else if (transition == "key-pending") {
            ui.window->resize(QSize(900, 480));
            QTRY_COMPARE(ui.root->height(), qreal(480));
            auto *band = named(rail, prefix + "Decade_1950");
            QVERIFY(band);
            auto *iface = QAccessible::queryAccessibleInterface(band);
            QVERIFY(iface && iface->actionInterface());
            iface->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
            QCOMPARE(rail->property("pendingFocusDecade").toInt(), 1950);
            {
                const AtSpeed whileItIsPending;
                pressKey(ui.window, Qt::Key_Right);
            }
            QCOMPARE(rail->property("pendingFocusDecade").toInt(), -1);
            // The superseded handoff must not move focus to the header afterwards.
            settle(ui.window);
            QCoreApplication::processEvents();
            QVERIFY(!rail->hasActiveFocus());
        } else if (transition.startsWith("bracket-")) {
            ui.window->resize(QSize(900, 480));
            QTRY_COMPARE(ui.root->height(), qreal(480));
            auto *band = named(rail, prefix + "Decade_1950");
            QVERIFY(band);
            if (transition == "bracket-pending") {
                auto *iface = QAccessible::queryAccessibleInterface(band);
                QVERIFY(iface && iface->actionInterface());
                iface->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
                QCOMPARE(rail->property("pendingFocusDecade").toInt(), 1950);
                QVERIFY(QMetaObject::invokeMethod(ui.window, "jumpToAdjacentMonth", Q_ARG(QVariant, -1)));
                QCOMPARE(rail->property("pendingFocusDecade").toInt(), -1);
            } else {
                click(ui.window, band);
                QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
                QCOMPARE(gridArea->property("activeYear").toInt(), 1960);
                pressKey(ui.window, Qt::Key_BracketLeft);
            }
            QTRY_COMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|1960-04-0"));
            QCOMPARE(rail->property("selectedDecade").toInt(), -1);
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1960);
            ui.verifyTileRenderedColor("icloud|1960-04-0", isGreenPixel, "Bracket navigation leaves sparse decade");
            if (transition == "bracket-pending") {
                QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYearMonth", Q_ARG(QVariant, 1954),
                                                  Q_ARG(QVariant, 5), Q_ARG(QVariant, QString())));
                ui.verifyTileRenderedColor("icloud|1954-05-0", isGreenPixel, "Direct sparse month after cancellation");
                // The cancelled handoff must not move focus to the header once its decade unpacks again.
                settle(ui.window);
                QCoreApplication::processEvents();
                QCOMPARE(rail->property("activeDecade").toInt(), 1950);
                QVERIFY(!rail->hasActiveFocus());
            }
        } else if (transition.startsWith("boundary-")) {
            if (transition == "boundary-direct") {
                QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYearMonth", Q_ARG(QVariant, 1954),
                                                  Q_ARG(QVariant, 5), Q_ARG(QVariant, QString())));
            } else {
                QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
                QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearMonthRequested", Q_ARG(int, 1954),
                                                  Q_ARG(int, 5), Q_ARG(QString, QString())));
            }
            QCoreApplication::processEvents();
            settle(ui.window);
            QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
            const qreal before = grid->property("contentY").toReal();
            int row = -1;
            QVERIFY(QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row),
                                              Q_ARG(qreal, 16), Q_ARG(qreal, before + 8)));
            if (row < 0)
                QVERIFY(QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row),
                                                  Q_ARG(qreal, 16), Q_ARG(qreal, before + 13)));
            QVERIFY(row >= 0);
            const int actualYear = ui.backend->rowModel()->yearForRow(row);
            QVERIFY(actualYear > 1954);
            wheel(ui.window, grid, -120); // already at the oldest boundary: no content movement
            QCOMPARE(grid->property("contentY").toReal(), before);
            QTRY_COMPARE(rail->property("selectedDecade").toInt(), -1);
            QCOMPARE(rail->property("activeDecade").toInt(), actualYear / 10 * 10);
        } else if (transition.endsWith("focus")) {
            auto *band = named(rail, prefix + "Decade_1990");
            QVERIFY(band && band->isVisible());
            band->forceActiveFocus(Qt::TabFocusReason);
            QVERIFY(band->hasActiveFocus());
            if (transition == "mouse-focus") {
                click(ui.window, band);
            } else {
                QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYear", Q_ARG(QVariant, 1995)));
            }
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
            QTRY_VERIFY(!band->isVisible());
            auto *header = named(rail, prefix + "DecadeHeader_1990");
            QVERIFY(header);
            QTRY_VERIFY(header->hasActiveFocus());
            pressKey(ui.window, Qt::Key_Return);
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|1999-10-0"));
        } else if (transition.startsWith("key-") || transition.startsWith("history-")) {
            // Deliver both actions synchronously, before Qt.callLater repositions the rail jump.
            QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
            if (transition.endsWith("month")) {
                QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearMonthRequested", Q_ARG(int, 1954),
                                                  Q_ARG(int, 5), Q_ARG(QString, QString())));
            } else {
                QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearRequested", Q_ARG(int, 1954)));
            }
            QVERIFY(rail->property("jumpInFlight").toBool());
            if (transition.startsWith("key-"))
                ui.backend->moveFocusHome();
            else
                ui.backend->goBack();
            QVERIFY(!rail->property("jumpInFlight").toBool());
            QCOMPARE(rail->property("selectedDecade").toInt(), -1);
            QCoreApplication::processEvents();
            QTRY_VERIFY(ui.visibleTile("icloud|2026-10-0"));
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2026-10-0"));
            // Observe between two queued positionings: the obsolete callback must not
            // settle the newer jump, even when both target the very same row.
            QQmlComponent observerComponent(&ui.engine);
            observerComponent.setData("import QtQuick\nQtObject { property var rail; property bool latched: false; "
                                      "function queue() { Qt.callLater(() => latched = rail.jumpInFlight) } }", QUrl());
            std::unique_ptr<QObject> observer(observerComponent.create());
            QVERIFY(observer);
            observer->setProperty("rail", QVariant::fromValue<QObject *>(rail));
            QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
            QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearRequested", Q_ARG(int, 1954)));
            QVERIFY(QMetaObject::invokeMethod(observer.get(), "queue"));
            QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
            QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearRequested", Q_ARG(int, 1954)));
            QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
            QVERIFY(observer->property("latched").toBool());
            QCOMPARE(rail->property("selectedDecade").toInt(), 1950);
        } else {
            click(ui.window, named(rail, prefix + "Decade_1950"));
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1950);
            QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
            if (transition == "count") {
                QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
                QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearMonthRequested", Q_ARG(int, 1954),
                                                  Q_ARG(int, 5), Q_ARG(QString, QString())));
                QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
                QCOMPARE(gridArea->property("activeYear").toInt(), 1954);
            }
            if (view == "days") {
                ui.verifyTileRenderedColor("icloud|1954-05-0", isGreenPixel, "Sparse oldest photo");
            } else {
                const QString cardName = view == "years" ? "yearCard_1954" : "monthCard_1954_5";
                QTRY_VERIFY(named(ui.root, cardName));
                QTRY_VERIFY(([&] {
                    QPointer<QQuickItem> hero = findItem(named(ui.root, cardName), [](QQuickItem *item) {
                        return item->property("compositeKey").toString() == "icloud|1954-05-0";
                    });
                    if (!hero)
                        return false;
                    ui.window->update();
                    const QImage frame = grabScene(ui.window);
                    if (!hero || frame.isNull())
                        return false;
                    const QPointF center = hero->mapToScene(QPointF(hero->width() / 2, hero->height() / 4));
                    const QPoint pixel = (center * frame.devicePixelRatio()).toPoint();
                    return frame.rect().contains(pixel) && isGreenPixel(frame.pixelColor(pixel));
                })());
            }
            if (transition == "count") {
                QVariantList buckets = rail->property("yearBuckets").toList();
                QVERIFY(!buckets.isEmpty());
                auto first = buckets.first().toMap();
                first["count"] = first.value("count").toInt() + 1;
                buckets[0] = first;
                QVERIFY(rail->setProperty("yearBuckets", buckets));
                QVERIFY(QMetaObject::invokeMethod(ui.backend.get(), "catalogUpdated"));
                settle(ui.window);
                QCOMPARE(rail->property("activeDecade").toInt(), 1950);
                ui.verifyTileRenderedColor("icloud|1954-05-0", isGreenPixel, "Catalog refresh retains sparse target");
                QVariantList remaining;
                for (const QVariant &bucket : buckets) {
                    if (bucket.toMap().value("year").toInt() != 1954)
                        remaining.append(bucket);
                }
                QVERIFY(rail->setProperty("yearBuckets", remaining));
                QTRY_COMPARE(rail->property("selectedDecade").toInt(), -1);
            } else if (transition.startsWith("wheel") || transition.startsWith("drag")) {
                auto *list = view == "days" ? grid : named(ui.root, view + "List");
                QVERIFY(list);
                const int year = gridArea->property("activeYear").toInt();
                const qreal before = list->property("contentY").toReal();
                const auto verifyRecovery = [&] {
                    QTRY_VERIFY(list->property("contentY").toReal() < before - 1);
                    // Years and Months pack short rows: releasing the requested date's pin, or
                    // the wheel ease still running, can carry the active year past a boundary.
                    if (view == "days")
                        QCOMPARE(gridArea->property("activeYear").toInt(), year);
                    QTRY_COMPARE(rail->property("selectedDecade").toInt(), -1);
                    QCOMPARE(rail->property("activeDecade").toInt(), gridArea->property("activeYear").toInt() / 10 * 10);
                };
                if (transition.startsWith("drag")) {
                    QPointer<QQuickItem> dragList = list;
                    const QPoint end = pressAndDrag(ui.window, list, QPoint(0, 24));
                    const auto release = qScopeGuard([&] {
                        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
                        if (dragList)
                            QMetaObject::invokeMethod(dragList.data(), "cancelFlick");
                    });
                    QTRY_VERIFY(list->property("dragging").toBool());
                    verifyRecovery(); // verify the held drag before any release momentum
                } else {
                    wheel(ui.window, list, 15);
                    verifyRecovery();
                }
            } else {
                ui.backend->setView("favorites");
                QTRY_COMPARE(rail->property("selectedDecade").toInt(), -1);
            }
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineRemovedControlsReleaseScope_data() {
        QTest::addColumn<bool>("heatmap");
        QTest::addColumn<QString>("transition");
        QTest::addColumn<QString>("view");
        for (const char *view : {"days", "years", "months"}) {
            for (bool heatmap : {false, true}) {
                for (const char *transition : {"resize", "year", "reset", "style", "hide", "pending-hide", "sidebar"}) {
                    const QByteArray name = QByteArray(view) + (heatmap ? "-heatmap-" : "-ribbon-") + transition;
                    QTest::newRow(name.constData()) << heatmap << QString::fromLatin1(transition)
                                                  << QString::fromLatin1(view);
                }
            }
        }
    }

    void timelineRemovedControlsReleaseScope() {
        QFETCH(bool, heatmap);
        QFETCH(QString, transition);
        QFETCH(QString, view);
        if (transition == "resize" && !isOffscreenPlatform())
            QSKIP("Deterministic resize requires offscreen");
        UiHarness ui;
        QVERIFY(ui.init("rail-focus-removal", "en", false,
                        transition == "resize" ? seedOutlierYearsCatalog : seedManyYearsCatalog));
        if (transition == "resize") {
            ui.window->resize(QSize(900, 480));
            QTRY_COMPARE(ui.root->height(), qreal(480));
        }
        if (view != "days") {
            click(ui.window, named(ui.root, "granularity_" + view));
            QTRY_COMPARE(ui.backend->gridGranularity(), view);
            QTRY_VERIFY(named(ui.root, view + "List") && named(ui.root, view + "List")->isVisible());
        }
        if (heatmap)
            pressChar(ui.window, 'T');
        auto *rail = named(ui.root, "scrubberRail");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(rail && grid);
        const QString prefix = heatmap ? "heatmap" : "timeline";
        if (transition == "year") {
            click(ui.window, named(rail, prefix + "Decade_1990"));
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        }
        const QString decade = transition == "year" ? "1990" : "2020";
        auto *header = named(rail, prefix + "DecadeHeader_" + decade);
        QVERIFY(header);
        header->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(header->hasActiveFocus());
        if (transition == "resize") {
            ui.window->resize(QSize(1120, 740));
            QTRY_VERIFY(!rail->property("decadeCollapsed").toBool());
            QTRY_VERIFY(ui.hasVisibleLibraryFocus());
            auto *year = named(rail, heatmap ? "heatmapYear_2025" : "timelineYear_2025");
            QVERIFY(year);
            year->forceActiveFocus(Qt::TabFocusReason);
            QVERIFY(year->hasActiveFocus());
            ui.window->resize(QSize(900, 480));
            QTRY_VERIFY(rail->property("decadeCollapsed").toBool());
        } else if (transition == "year") {
            pressKey(ui.window, Qt::Key_Tab);
            auto *year = named(rail, heatmap ? "heatmapYear_1999" : "timelineYear_1999");
            QVERIFY(year);
            QTRY_VERIFY(year->hasActiveFocus());
            for (int i = 0; i < 24 && rail->property("activeDecade").toInt() == 1990; ++i) {
                wheel(ui.window, view == "days" ? grid : named(ui.root, view + "List"), 360);
                QTest::qWait(30);
            }
            QTRY_VERIFY(rail->property("activeDecade").toInt() != 1990);
        } else if (transition == "style") {
            pressChar(ui.window, 'T');
        } else if (transition == "hide" || transition == "pending-hide") {
            if (transition == "pending-hide") {
                auto *band = named(rail, prefix + "Decade_2010");
                QVERIFY(band);
                auto *iface = QAccessible::queryAccessibleInterface(band);
                QVERIFY(iface && iface->actionInterface());
                iface->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
                QCOMPARE(rail->property("pendingFocusDecade").toInt(), 2010);
            }
            ui.backend->openViewer(0);
            QTRY_VERIFY(ui.backend->viewerOpen());
            // Drain or cancel the requested handoff before checking the visible focus target.
            QTRY_COMPARE(rail->property("pendingFocusDecade").toInt(), -1);
            QTRY_VERIFY(!rail->hasActiveFocus());
            QTRY_VERIFY(ui.window->activeFocusItem() && ui.window->activeFocusItem()->isVisible());
            pressKey(ui.window, Qt::Key_Space);
            QTRY_VERIFY(!ui.backend->viewerOpen());
        } else if (transition == "sidebar") {
            auto *status = named(ui.root, "syncStatusButton");
            QVERIFY(status);
            status->forceActiveFocus(Qt::TabFocusReason);
            QTRY_VERIFY(status->hasActiveFocus());
            pressChar(ui.window, 'S');
            QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
        } else {
            // Simulate an asynchronous bucket-model replacement without moving keyboard focus.
            auto wrapper = ui.engine.newQObject(rail);
            const auto buckets = wrapper.property("yearBuckets");
            QPointer<QQuickItem> removedHeader(header);
            auto replacement = ui.engine.newArray();
            quint32 count = 0;
            for (quint32 i = 0; i < buckets.property("length").toUInt(); ++i) {
                if (buckets.property(i).property("year").toInt() < 2020)
                    replacement.setProperty(count++, buckets.property(i));
            }
            wrapper.setProperty("yearBuckets", replacement);
            QTRY_VERIFY(!removedHeader);
        }
        if (transition != "hide" && transition != "pending-hide")
            QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        QVERIFY(!rail->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineActiveGroupFollowsLibraryNavigation_data() {
        timelineExtremeSpanScrollsWithinRail_data();
    }

    void timelineActiveGroupFollowsLibraryNavigation() {
        QFETCH(bool, heatmap);
        if (!isOffscreenPlatform())
            QSKIP("Deterministic resize requires offscreen");
        UiHarness ui;
        QVERIFY(ui.init("active-group-visibility", "en", false,
                        [](const QString &data, const QString &root) {
                            return seedTimelineYearsCatalog(data, root, 1720);
                        }));
        ui.window->resize(QSize(900, 480));
        if (heatmap)
            pressChar(ui.window, 'T');
        const QString prefix = heatmap ? "heatmap" : "timeline";
        auto *rail = named(ui.root, "scrubberRail");
        auto *viewport = named(rail, prefix + "DecadesViewport");
        QVERIFY(viewport);
        QVERIFY(ui.backend->goToDate("1725-10-15"));
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1720);
        const QString target = heatmap ? "heatmapYear_1725" : "timelineYear_1725";
        QTRY_VERIFY(named(rail, target) && inViewport(named(rail, target), viewport));
        ui.verifyTileRenderedColor("icloud|1725-10-0", isGreenPixel, "Oldest decade navigation");
        const qreal before = viewport->property("contentY").toReal();
        QVERIFY(before > 0);
        waylandWheel(ui.window, viewport, 3);
        QTRY_VERIFY(viewport->property("contentY").toReal() < before - 1);
        auto *scroller = viewport->findChild<QObject *>("decadeWheelScroller");
        if (scroller)
            QTRY_VERIFY(!scroller->property("easing").toBool());
        QCoreApplication::processEvents();
        QCOMPARE(rail->property("activeDecade").toInt(), 1720);
        QVERIFY(viewport->property("contentY").toReal() < before - 1);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineExtremeSpanScrollsWithinRail_data() {
        QTest::addColumn<bool>("heatmap");
        QTest::newRow("ribbon") << false;
        QTest::newRow("heatmap") << true;
    }

    void timelineExtremeSpanScrollsWithinRail() {
        QFETCH(bool, heatmap);
        if (!isOffscreenPlatform())
            QSKIP("Deterministic resize requires offscreen");
        UiHarness ui;
        QVERIFY(ui.init("extreme-decades", "en", false,
                        [](const QString &data, const QString &root) {
                            return seedTimelineYearsCatalog(data, root, 1820);
                        }));
        ui.window->resize(QSize(900, 480));
        QTRY_COMPARE(ui.root->width(), qreal(900));
        if (heatmap)
            pressChar(ui.window, 'T');
        settle(ui.window);
        const QString prefix = heatmap ? "heatmap" : "timeline";
        auto *rail = named(ui.root, "scrubberRail");
        click(ui.window, named(rail, prefix + "Decade_1990"));
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        settle(ui.window);
        auto *bottom = named(rail, prefix + "Decade_1820");
        QVERIFY(bottom);
        auto *viewport = named(rail, prefix + "DecadesViewport");
        QVERIFY2(viewport || bottom->mapToItem(rail, QPointF(0, bottom->height())).y() <= rail->height(),
                 "Resting decade bands overflow without a scrollable fallback");
        QVERIFY(viewport);
        QVERIFY(viewport->property("contentHeight").toReal() > viewport->height());
        auto *grid = named(ui.root, "gridList");
        QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
        const qreal gridY = grid->property("contentY").toReal();
        const auto fits = [viewport](QQuickItem *item) {
            const QRectF bounds = item->mapRectToItem(viewport, item->boundingRect());
            return viewport->boundingRect().adjusted(-0.5, -0.5, 0.5, 0.5).contains(bounds);
        };
        for (int decade : {1820, 2020}) {
            auto *band = named(rail, prefix + "Decade_" + QString::number(decade));
            QVERIFY(band);
            band->forceActiveFocus(Qt::TabFocusReason);
            QTRY_VERIFY(band->hasActiveFocus() && fits(band));
            QCOMPARE(grid->property("contentY").toReal(), gridY);
        }
        waylandWheel(ui.window, viewport, -3);
        QTRY_VERIFY(viewport->property("contentY").toReal() > 0);
        QCOMPARE(grid->property("contentY").toReal(), gridY);
        waylandWheel(ui.window, viewport, 3);
        // WheelScroller finishes within half a pixel of its target.
        QTRY_VERIFY(qAbs(viewport->property("contentY").toReal()) < 0.5);
        touchpadScroll(ui.window, viewport->mapToScene(QPointF(viewport->width() / 2, viewport->height() / 2)), -120, 3, 8);
        QTRY_VERIFY(viewport->property("contentY").toReal() > 0);
        QTRY_VERIFY(bottom->mapToItem(rail, QPointF(0, bottom->height())).y() <= rail->height() + 0.5);
        QCOMPARE(grid->property("contentY").toReal(), gridY);
        click(ui.window, bottom);
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1820);
        const QString target = heatmap ? "heatmapMonth_1825_10" : "timelineYear_1825";
        click(ui.window, named(rail, target));
        ui.verifyTileRenderedColor("icloud|1825-10-0", isGreenPixel, "Extreme archive October 1825");
        ui.window->resize(QSize(1120, 740));
        QTRY_COMPARE(ui.root->height(), qreal(740));
        QTRY_COMPARE(viewport->property("contentHeight").toReal(), viewport->height());
        QTRY_COMPARE(viewport->property("contentY").toReal(), qreal(0));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineFlatShortRailKeepsYearsReachable() {
        UiHarness ui;
        QVERIFY(ui.init("flat-short-rail", "en", false, seedManyYearsCatalog));
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail);
        auto buckets = rail->property("yearBuckets").toList();
        QVERIFY(buckets.size() >= 10);
        buckets = buckets.mid(0, 10);
        QVERIFY(rail->setProperty("yearBuckets", buckets));
        // Isolate the rail's layout contract from native window/header dimensions.
        QVERIFY(QQmlProperty(rail, "anchors.bottom", &ui.engine).reset());
        settle(ui.window);
        const qreal required = rail->property("minimumExpandedYearHeight").toReal() + 9 * 16;
        rail->setHeight(required - 8 + 38);
        settle(ui.window);
        QTRY_VERIFY(!rail->property("decadeCollapsed").toBool());
        QVERIFY(rail->property("usableRailHeight").toReal() < required);
        auto *year = named(rail, "timelineYear_2026");
        QVERIFY(year);
        click(ui.window, year);
        QVERIFY(!year->property("isExpanded").toBool());
        for (int value : {2026, 2017}) {
            auto *item = named(rail, "timelineYear_" + QString::number(value));
            QVERIFY(item);
            const QRectF bounds = item->mapRectToItem(rail, item->boundingRect());
            QVERIFY(bounds.top() >= -0.5 && bounds.bottom() <= rail->height() + 0.5);
        }
        click(ui.window, named(rail, "timelineYear_2017"));
        ui.verifyTileRenderedColor("icloud|2017-10-0", isGreenPixel, "Flat year-only navigation");
        rail->setHeight(required + 60 + 38);
        QTRY_VERIFY(year->property("allowInlineExpand").toBool());
        auto *october = ui.scrollScrubberToMonth(2026, 10);
        QVERIFY(october);
        click(ui.window, october);
        ui.verifyTileRenderedColor("icloud|2026-10-0", isGreenPixel, "Flat month expansion recovers");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Dense decades may allow inline months or retain year-only navigation depending on
    // available height. Check both budgets using actual target bounds and fixture pixels.
    void timelineCrowdedDecadesKeepYearsInsideRail() {
        if (!isOffscreenPlatform())
            QSKIP("Deterministic resize requires offscreen");
        UiHarness ui;
        QVERIFY(ui.init("timeline-crowded", "en", false,
                        [](const QString &data, const QString &root) {
                            return seedTimelineYearsCatalog(data, root, 1900);
                        }));
        ui.window->resize(QSize(900, 480));
        QTRY_COMPARE(ui.root->width(), qreal(900));
        QTRY_COMPARE(ui.root->height(), qreal(480));
        settle(ui.window);
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail);
        QTRY_VERIFY(rail->property("decadeCollapsed").toBool());
        click(ui.window, named(rail, "timelineDecade_1990"));
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        for (int height : {480, 520, 700}) {
            ui.window->resize(QSize(900, height));
            QTRY_COMPARE(ui.root->height(), qreal(height));
            settle(ui.window);
            auto *year = named(rail, "timelineYear_1994");
            QVERIFY(year);
            QTest::mouseMove(ui.window, QPoint(2, 2));
            QTest::mouseMove(ui.window, year->mapToScene(QPointF(year->width() / 2, year->height() / 2)).toPoint());
            QTRY_VERIFY(!year->property("allowInlineExpand").toBool() || year->property("isExpanded").toBool());
            if (height == 700)
                QTRY_VERIFY(year->property("isExpanded").toBool());
            settle(ui.window);
            if (year->property("isExpanded").toBool()) {
                for (int month : {12, 1}) {
                    auto *target = named(rail, "timelineMonth_1994_" + QString::number(month));
                    QVERIFY(target && inViewport(target, year) && inViewport(target, rail));
                    auto *caption = named(target, "timelineMonthCaption");
                    if (!caption) {
                        const auto labels = target->findChildren<QQuickItem *>();
                        for (auto *item : labels) {
                            if (item->property("text").isValid()) {
                                caption = item;
                                break;
                            }
                        }
                    }
                    QVERIFY(caption);
                    QVERIFY2(caption->property("paintedHeight").toReal() <= target->height() + 0.5,
                             "Month caption overlaps its neighboring row");
                    QVERIFY(target->mapToItem(year, QPointF(0, target->height())).y() <= year->height() + 0.5);
                    QVERIFY(target->mapToItem(rail, QPointF(0, target->height())).y() <= rail->height() + 0.5);
                    click(ui.window, target);
                    const QString id = month == 12 ? "icloud|1994-12-0" : "icloud|1994-01-0";
                    ui.verifyTileRenderedColor(id, isGreenPixel, "Crowded Ribbon month target");
                }
            }
            for (int value = 1900; value <= 2020; value += 10) {
                auto *band = named(rail, value == 1990 ? "timelineDecadeHeader_1990"
                                                      : "timelineDecade_" + QString::number(value));
                QVERIFY(band && inViewport(band, rail));
                QVERIFY(band->mapToItem(rail, QPointF(0, band->height())).y() <= rail->height() + 0.5);
            }
            click(ui.window, year);
            QTRY_COMPARE(rail->property("activeYear").toInt(), 1994);
        }
        pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("heatmap"));
        auto *june = named(rail, "heatmapMonth_1994_6");
        QVERIFY(june && inViewport(june, rail));
        click(ui.window, june);
        ui.verifyTileRenderedColor("icloud|1994-06-0", isRedPixel, "Crowded Heatmap June 1994");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineTranslatedDecadeLabelsFit_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("heatmap");
        for (const char *language : {"fr", "hi", "da", "ar"}) {
            for (bool heatmap : {false, true}) {
                const QByteArray name = QByteArray(language) + (heatmap ? "-heatmap" : "-ribbon");
                QTest::newRow(name.constData()) << QString::fromLatin1(language) << heatmap;
            }
        }
    }

    void timelineTranslatedDecadeLabelsFit() {
        QFETCH(QString, language);
        QFETCH(bool, heatmap);
        UiHarness ui;
        QVERIFY(ui.init("translated-decade-fit", language, false, seedManyYearsCatalog));
        if (heatmap)
            pressChar(ui.window, 'T');
        auto *rail = named(ui.root, "scrubberRail");
        auto *band = named(rail, heatmap ? "heatmapDecade_2010" : "timelineDecade_2010");
        QVERIFY(band && band->isVisible());
        const auto labelForBand = [&]() -> QQuickItem * {
            for (auto *item : band->findChildren<QQuickItem *>())
                if (item->property("text").toString().contains("2010"))
                    return item;
            return nullptr;
        };
        for (int state = 0; state < (heatmap ? 2 : 1); ++state) {
            if (state == 1) {
                click(ui.window, named(rail, "heatmapPinToggle"));
                QTest::mouseMove(ui.window, QPoint(2, 2));
                QTRY_VERIFY(!ui.backend->heatmapPinned());
                QTRY_VERIFY(!named(rail, "heatmapTimeline")->property("expanded").toBool());
            }
            auto *label = labelForBand();
            QVERIFY(label && label->isVisible());
            settle(ui.window);
            QTRY_VERIFY2(label->property("paintedWidth").toReal() <= label->width() + 0.5,
                         qPrintable(label->property("text").toString()));
            auto *panel = named(rail, heatmap ? "heatmapTimeline" : "fisheyeTimeline");
            QVERIFY(panel);
            const QRectF bounds = label->mapRectToItem(panel, label->boundingRect());
            QVERIFY(bounds.left() >= -0.5 && bounds.right() <= panel->width() + 0.5);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 14d. Adaptive collapse keys off populated year count vs rail height (not calendar span),
    //      so stray EXIF outliers (1904, 1970) in a 12-year library stay flat at normal height,
    //      collapse when shrunk so hovering never overflows, and recover on resize; also checks Danish & RTL.
    void timelineAdaptivelyCollapsesByCountAndHeight() {
        if (isOffscreenPlatform()) {
            UiHarness ui;
            QVERIFY(ui.init("timeline-outliers", "en", false, seedOutlierYearsCatalog));
            ui.window->resize(QSize(1120, 740));
            settle(ui.window);

            auto *rail = named(ui.root, "scrubberRail");
            QVERIFY(rail && rail->isVisible());
            // 14 populated years spanning 122 calendar years (1904..2026) fit flat at 740px.
            QTRY_VERIFY(!rail->property("decadeCollapsed").toBool());
            QVERIFY(inViewport(named(rail, "timelineYear_2026"), rail));
            QVERIFY(inViewport(named(rail, "timelineYear_1970"), rail));
            QVERIFY(inViewport(named(rail, "timelineYear_1904"), rail));

            // At 900x480, expanding a flat year to ~156 px would overflow 14 rows; collapse kicks in
            // so hovering an unpacked year keeps all months and the bottom decade inside the rail.
            ui.window->resize(QSize(900, 480));
            QTRY_VERIFY(rail->property("decadeCollapsed").toBool());
            settle(ui.window);
            auto *may2025 = ui.scrollScrubberToMonth(2025, 5);
            QVERIFY(may2025 != nullptr);
            settle(ui.window);
            QVERIFY(inViewport(may2025, rail));
            auto *dec1900 = named(rail, "timelineDecade_1900");
            QVERIFY(dec1900 && inViewport(dec1900, rail));
            const QPointF bottomRight = dec1900->mapToItem(rail, QPointF(dec1900->width(), dec1900->height()));
            QVERIFY(bottomRight.y() <= rail->height() + 0.5);

            // Restoring height returns smoothly to flat years.
            ui.window->resize(QSize(1120, 740));
            QTRY_VERIFY(!rail->property("decadeCollapsed").toBool());
            QTRY_VERIFY(named(rail, "timelineYear_1970") && inViewport(named(rail, "timelineYear_1970"), rail));
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }

        // Localized Danish (light) and Arabic RTL (dark) render collapsed decades cleanly.
        for (const auto &cfg : {std::pair<QString, bool>{"da", true}, std::pair<QString, bool>{"ar", false}}) {
            UiHarness ui;
            QVERIFY(ui.init("timeline-many-" + cfg.first, cfg.first, cfg.second, seedManyYearsCatalog));
            if (isOffscreenPlatform())
                ui.window->resize(QSize(1120, 740));
            settle(ui.window);
            auto *rail = named(ui.root, "scrubberRail");
            QTRY_VERIFY(rail && rail->property("decadeCollapsed").toBool());
            QVERIFY(inViewport(named(rail, "timelineDecade_1990"), rail));
            QVERIFY(ui.snapshot("decades-" + cfg.first));
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    void timelineScalesOnLargeMonitor() {
        UiHarness ui;
        QVERIFY(ui.init("timeline-large-monitor", "en", false, seedMultiYearCatalog));
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail && rail->isVisible());

        // Baseline stays exact 76px at 1440x900 even with the sidebar hidden.
        ui.window->resize(1440, 900);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(1440, 900));
        pressChar(ui.window, 'S');
        settle(ui.window);
        QCOMPARE(int(rail->width()), 76);
        pressChar(ui.window, 'S');
        settle(ui.window);

        // Short wide window (2080x700) respects the height cap and stays exact 76px.
        ui.window->resize(2080, 700);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(2080, 700));
        settle(ui.window);
        QCOMPARE(int(rail->width()), 76);

        // Large monitor (2080x1386) scales both Ribbon and Pinned Heatmap.
        ui.window->resize(2080, 1386);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(2080, 1386));
        settle(ui.window);
        QVERIFY2(rail->width() > 82, qPrintable(QString::number(rail->width())));

        click(ui.window, named(rail, "timelineStyleToggle"));
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("heatmap"));
        settle(ui.window);
        QVERIFY2(rail->width() > 200, qPrintable(QString::number(rail->width())));

        // Verify unpinned heatmap expands on hover and callout clears the expanded peek panel.
        click(ui.window, named(rail, "heatmapPinToggle"));
        QTRY_VERIFY(!ui.backend->heatmapPinned());
        settle(ui.window);
        QVERIFY2(rail->width() > 60 && rail->width() < 80, qPrintable(QString::number(rail->width())));
        auto *heatmap = named(rail, "heatmapTimeline");
        QVERIFY(heatmap);
        const QPoint hoverRail = heatmap->mapToScene(QPointF(heatmap->width() / 2.0, heatmap->height() / 2.0)).toPoint();
        QTest::mouseMove(ui.window, hoverRail);
        QTRY_VERIFY(heatmap->width() > 200);
        auto *monthCell = named(rail, "heatmapMonth_2019_3");
        QVERIFY(monthCell);
        const QPoint hoverMonth = monthCell->mapToScene(QPointF(monthCell->width() / 2.0, monthCell->height() / 2.0)).toPoint();
        QTest::mouseMove(ui.window, hoverMonth);
        auto *callout = named(rail, "timelineCallout");
        QTRY_VERIFY(callout && callout->isVisible());
        settle(ui.window);
        const QRectF calloutRect = sceneRect(callout);
        const QRectF panelRect = sceneRect(heatmap);
        QVERIFY2(calloutRect.right() <= panelRect.left() + 0.5,
                 qPrintable(QStringLiteral("callout right=%1 overlaps panel left=%2")
                                .arg(calloutRect.right()).arg(panelRect.left())));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #915: a search for a town ends in the photos near it, and the timeline in a stop that leads there.
    void timelineLeadsToTheNearbyPhotos_data() {
        QTest::addColumn<QString>("style");
        QTest::addColumn<char>("layout");
        for (const QString &style : {QString("fisheye"), QString("heatmap")}) {
            QTest::newRow(qPrintable(style + "-days")) << style << '3';
            QTest::newRow(qPrintable(style + "-all")) << style << '4';
        }
    }

    void timelineLeadsToTheNearbyPhotos() {
        QFETCH(QString, style);
        QFETCH(char, layout);
        UiHarness ui;
        // The town's own are of one month, which alone has no timeline.
        searchSolvang(ui, "timeline-nearby-" + style + layout, "asset_id LIKE '2019-03-%'", "local_day > 20220000");
        if (QTest::currentTestFailed())
            return;
        auto *rail = named(ui.root, "scrubberRail");
        auto *area = named(ui.root, "gridArea");
        QVERIFY(rail && area);
        QTRY_VERIFY(rail->isVisible());
        pressChar(ui.window, layout);
        if (style == "heatmap")
            pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), style);
        QTRY_COMPARE(topOf(ui), layout == '4' ? QString("2019-03-0") : QString("[2019-03-0]"));
        settle(ui.window);
        const auto stop = [&] { return named(rail, "timelineNearby"); };
        auto *year = named(rail, style == "heatmap" ? "heatmapYear_2019" : "timelineYear_2019");
        QVERIFY(stop() && year);
        QVERIFY(inViewport(stop(), rail));
        QVERIFY2(sceneRect(year).bottom() <= sceneRect(named(rail, "timelineNearbyDivider")).top(), "the years end above the stop");
        QCOMPARE(stop()->height(), qreal(24));
        QVERIFY(std::abs(stop()->width() - rail->width()) < 16);
        QCOMPARE(QAccessible::queryAccessibleInterface(stop())->text(QAccessible::Name), QString("Near Solvang, 360 items"));
        QCOMPARE(QAccessible::queryAccessibleInterface(stop())->role(), QAccessible::Button);
        QCOMPARE(rail->property("activeYear").toInt(), 2019);
        const QColor resting = stopColor(ui), accent = rail->property("themeObj").value<QObject *>()->property("accent").value<QColor>();
        QVERIFY(!drawn(ui, stop(), accent));

        // Hovered, it says whose they are and how many.
        QTest::mouseMove(ui.window, sceneRect(stop()).center().toPoint());
        QTRY_VERIFY(rail->property("calloutVisible").toBool());
        QCOMPARE(rail->property("calloutDate").toString(), QString("Near Solvang"));
        QCOMPARE(rail->property("calloutMeta").toString(), QString("360 items"));

        click(ui.window, stop());
        QTRY_COMPARE(topOf(ui), QString("[2026-12-0]"));
        QTRY_COMPARE(rail->property("activeYear").toInt(), chitra::kNearbyDay);
        QCOMPARE(rail->property("activeMonth").toInt(), 0);
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "first photo near the town");
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2026-12-0"));
        QTest::mouseMove(ui.window, sceneRect(area).center().toPoint());
        QTRY_VERIFY(stopColor(ui) != resting);
        QTRY_VERIFY(!rail->property("calloutVisible").toBool());
        QVERIFY(drawn(ui, stop(), accent));
        QVERIFY(ui.snapshot("active"));
        QVERIFY(!named(ui.root, "denseDatePill")->isVisible()); // the heading itself is there

        // Below the heading, the photos’ own dates aren't its business.
        auto *grid = named(ui.root, "gridList");
        auto *scroller = ui.window->findChild<QObject *>("gridWheelScroller");
        wheel(ui.window, grid, -360);
        QTRY_VERIFY(scrollStopped(scroller) && !topOf(ui).startsWith('['));
        QCOMPARE(rail->property("activeYear").toInt(), chitra::kNearbyDay);
        QCOMPARE(area->property("activeMonthLabel").toString(), QString("Near Solvang"));
        QCOMPARE(named(ui.root, "denseDatePill")->isVisible(), layout == '4');
        if (layout == '4') {
            auto *label = findItem(named(ui.root, "denseDatePill"), [](QQuickItem *item) { return item->property("text").isValid(); });
            QCOMPARE(label->property("text").toString(), QString("Near Solvang"));
        }

        // One step of the history, there and back.
        ui.backend->goBack();
        QTRY_COMPARE(topOf(ui), layout == '4' ? QString("2019-03-0") : QString("[2019-03-0]"));
        QCOMPARE(ui.backend->activeView(), QString("search"));
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2019);
        QCOMPARE(rail->property("activeMonth").toInt(), 3);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "the town's own photo");
        ui.backend->goForward();
        QTRY_COMPARE(rail->property("activeYear").toInt(), chitra::kNearbyDay);

        // By keyboard, last on the rail.
        for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Space}) {
            ui.backend->moveFocusHome();
            QTRY_COMPARE(rail->property("activeYear").toInt(), 2019);
            named(rail, style == "heatmap" ? "heatmapYear_2019" : "timelineYear_2019")->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Tab);
            QTRY_VERIFY(stop()->hasActiveFocus());
            pressKey(ui.window, key);
            QTRY_COMPARE(topOf(ui), QString("[2026-12-0]"));
            QTRY_COMPARE(rail->property("activeYear").toInt(), chitra::kNearbyDay);
            QVERIFY(stop()->hasActiveFocus());
        }

        // The wheel back up is in the town's own again.
        for (int i = 0; i < 4 && rail->property("activeYear").toInt() < 0; ++i) {
            wheel(ui.window, grid, 360);
            QTRY_VERIFY(scrollStopped(scroller));
        }
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2019);
        QCOMPARE(rail->property("activeMonth").toInt(), 3);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Few of them can't bring their heading to the top. The stop they were reached by is the active one all the same,
    // until the photos are scrolled. ] and [ go there and back.
    void timelineKeepsTheNearbyStopWhenTheyAreFew() {
        UiHarness ui;
        searchSolvang(ui, "timeline-nearby-few", "local_day > 20250000", "asset_id IN ('2019-03-0', '2019-03-1')",
                      catalogBatchSidecar(ui.dir.path()));
        if (QTest::currentTestFailed())
            return;
        auto *rail = named(ui.root, "scrubberRail");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(rail && grid);
        QTRY_VERIFY(rail->isVisible() && named(rail, "timelineNearby"));
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2026);
        const auto active = [&] { return qMakePair(rail->property("activeYear").toInt(), rail->property("activeMonth").toInt()); };
        const auto nearby = qMakePair(chitra::kNearbyDay, 0);

        click(ui.window, named(rail, "timelineNearby"));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "first photo near the town");
        QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
        settle(ui.window);
        QVERIFY(grid->property("atYEnd").toBool() && topOf(ui).contains("2025-"));
        QCOMPARE(active(), nearby);
        // Nor does a sync take it away.
        QVERIFY(QMetaObject::invokeMethod(ui.backend.get(), "catalogUpdated"));
        settle(ui.window);
        QCOMPARE(active(), nearby);
        // The wheel does, also where it can't move the photos any further.
        wheel(ui.window, grid, -120);
        QTRY_COMPARE(active().first, 2025);

        // ] from the oldest month; there it ends. [ comes back.
        QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearMonthRequested", Q_ARG(int, 2025), Q_ARG(int, 2), Q_ARG(QString, QString())));
        QTRY_COMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2025-02-0"));
        grid->forceActiveFocus();
        pressChar(ui.window, ']');
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2025-01-0"));
        QTRY_COMPARE(active(), qMakePair(2025, 1));
        for (int i = 0; i < 2; ++i) {
            pressChar(ui.window, ']');
            QTRY_COMPARE(active(), nearby);
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-0"));
        }
        pressChar(ui.window, '[');
        QTRY_COMPARE(active(), qMakePair(2025, 1));
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2025-01-0"));

        // A photo picked there is the stop's too, and one of the town's own is of its month.
        click(ui.window, ui.visibleTile("icloud|2019-03-1"));
        QCOMPARE(active(), nearby);
        click(ui.window, ui.visibleTile("icloud|2025-01-0"));
        QCOMPARE(active(), qMakePair(2025, 1));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Years and Months show the town's own photos only: the stop opens the last layout with single photos.
    void timelineNearbyStopLeavesYearsAndMonths_data() {
        QTest::addColumn<char>("tiles");
        QTest::addColumn<QString>("cards");
        QTest::newRow("days-months") << '3' << "months";
        QTest::newRow("all-months") << '4' << "months";
        QTest::newRow("all-years") << '4' << "years";
    }

    void timelineNearbyStopLeavesYearsAndMonths() {
        QFETCH(char, tiles);
        QFETCH(QString, cards);
        UiHarness ui;
        searchSolvang(ui, "timeline-nearby-cards", "local_day > 20250000 OR asset_id LIKE '2019-03-%'", "local_day BETWEEN 20200000 AND 20250000");
        if (QTest::currentTestFailed())
            return;
        auto *rail = named(ui.root, "scrubberRail");
        pressChar(ui.window, tiles);
        const QString grid = ui.backend->gridGranularity();
        QCOMPARE(grid, tiles == '3' ? QString("days") : QString("all"));
        pressChar(ui.window, cards == "months" ? '2' : '1');
        QTRY_COMPARE(ui.backend->gridGranularity(), cards);
        QTRY_VERIFY(named(ui.root, cards + "List") && named(ui.root, cards + "List")->isVisible());
        QTRY_VERIFY(rail->isVisible() && named(rail, "timelineNearby"));
        settle(ui.window);
        click(ui.window, named(rail, "timelineNearby"));
        QTRY_COMPARE(ui.backend->gridGranularity(), grid);
        QTRY_COMPARE(topOf(ui), QString("[2024-12-0]"));
        QTRY_COMPARE(rail->property("activeYear").toInt(), chitra::kNearbyDay);
        ui.verifyTileRenderedColor("icloud|2024-12-0", isGreenPixel, "first photo near the town");
        ui.backend->goBack();
        QTRY_COMPARE(ui.backend->gridGranularity(), cards);
        QCOMPARE(ui.backend->activeView(), QString("search"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Years in decades: the oldest one, next to the stop, is open then, and every year stays above the stop.
    void timelineNearbyStopBelowDecades() {
        UiHarness ui;
        searchSolvang(ui, "timeline-nearby-decades", "asset_id NOT LIKE '1994-06-%'", "asset_id LIKE '1994-06-%'", {}, seedManyYearsCatalog);
        if (QTest::currentTestFailed())
            return;
        useDefaultWindowSize(ui.window);
        auto *rail = named(ui.root, "scrubberRail");
        QTRY_VERIFY(rail->isVisible() && rail->property("decadeCollapsed").toBool());
        for (const QString &style : {QString("timeline"), QString("heatmap")}) {
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 2020);
            settle(ui.window);
            auto *oldest = named(rail, style + "Decade_1950");
            auto *stop = named(rail, "timelineNearby");
            QVERIFY(oldest && stop && inViewport(stop, rail));
            QVERIFY(inViewport(oldest, rail) && sceneRect(oldest).bottom() <= sceneRect(stop).top());
            click(ui.window, stop);
            ui.verifyTileRenderedColor("icloud|1994-06-0", isRedPixel, "first photo near the town");
            QTRY_COMPARE(rail->property("activeYear").toInt(), chitra::kNearbyDay);
            QCOMPARE(rail->property("activeDecade").toInt(), 1950);
            QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
            settle(ui.window);
            QVERIFY(ui.snapshot(style));
            // A decade chosen from there is in charge again.
            click(ui.window, named(rail, style + "Decade_1970"));
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1970);
            QTRY_COMPARE(rail->property("activeYear").toInt(), 1979);
            QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
            settle(ui.window);
            // A drag unfolds it too, on its way to the years in it.
            const auto centerOf = [&](const QString &name) { return sceneRect(named(rail, name)).center().toPoint(); };
            QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, centerOf("timelineNearby"));
            QTRY_COMPARE(rail->property("activeYear").toInt(), chitra::kNearbyDay);
            settle(ui.window);
            QTest::mouseMove(ui.window, centerOf(style + "Decade_1990"));
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
            settle(ui.window);
            const QString year = (style == "timeline" ? "timelineYear_" : "heatmapYear_") + QString("1995");
            QTRY_VERIFY(named(rail, year));
            settle(ui.window);
            QTest::mouseMove(ui.window, centerOf(year));
            if (style == "heatmap")
                QTRY_COMPARE(rail->property("activeYear").toInt(), 1995);
            else
                QTRY_COMPARE(rail->property("expandedYear").toInt(), 1995); // its months are next
            QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, centerOf(year));
            settle(ui.window);
            ui.backend->moveFocusHome();
            pressChar(ui.window, 'T');
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Held down, the pointer goes along the timeline and the photos follow: over the months, past the oldest year to
    // the ones nearby, and back. It is one step of the history.
    void timelineDragReachesTheNearbyPhotos_data() {
        QTest::addColumn<QString>("style");
        QTest::newRow("ribbon") << "fisheye";
        QTest::newRow("grid") << "heatmap";
    }

    void timelineDragReachesTheNearbyPhotos() {
        QFETCH(QString, style);
        UiHarness ui;
        searchSolvang(ui, "timeline-nearby-drag", "local_day > 20250000", "local_day BETWEEN 20200000 AND 20250000");
        if (QTest::currentTestFailed())
            return;
        auto *rail = named(ui.root, "scrubberRail");
        QTRY_VERIFY(rail->isVisible() && named(rail, "timelineNearby"));
        if (style == "heatmap")
            pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), style);
        settle(ui.window);
        const auto active = [&] { return qMakePair(rail->property("activeYear").toInt(), rail->property("activeMonth").toInt()); };
        const auto centerOf = [&](QQuickItem *item) { return sceneRect(item).center().toPoint(); };
        // A few moves on the way, as a hand makes them.
        const auto dragTo = [&](const std::function<QQuickItem *()> &target) {
            for (int i = 0; i < 3; ++i) {
                QTest::mouseMove(ui.window, centerOf(target()) + QPoint(i, 0));
                settle(ui.window);
            }
        };
        auto *june = ui.scrollScrubberToMonth(2025, 6);
        QVERIFY(june);
        settle(ui.window);
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, centerOf(june));
        QTRY_COMPARE(active(), qMakePair(2025, 6));
        QTRY_COMPARE(topOf(ui), QString("[2025-06-0]"));
        dragTo([&] { return ui.findMonthDelegate(2025, 3); });
        QTRY_COMPARE(active(), qMakePair(2025, 3));
        QTRY_COMPARE(topOf(ui), QString("[2025-03-0]"));
        dragTo([&] { return named(rail, "timelineNearby"); });
        QTRY_COMPARE(active(), qMakePair(chitra::kNearbyDay, 0));
        QTRY_COMPARE(topOf(ui), QString("[2024-12-0]"));
        QCOMPARE(rail->property("calloutDate").toString(), QString("Near Solvang"));
        if (style == "fisheye") // unfolds the year on the way
            dragTo([&] { return named(rail, "timelineYear_2026"); });
        QTRY_VERIFY(ui.findMonthDelegate(2026, 5));
        dragTo([&] { return ui.findMonthDelegate(2026, 5); });
        QTRY_COMPARE(active(), qMakePair(2026, 5));
        QTRY_COMPARE(topOf(ui), QString("[2026-05-0]"));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, centerOf(ui.findMonthDelegate(2026, 5)));
        settle(ui.window);
        // Released, the pointer only points.
        dragTo([&] { return ui.findMonthDelegate(2026, 9); });
        QCOMPARE(active(), qMakePair(2026, 5));
        // A drag that ends beside the rail leaves nothing of it over the photos.
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, centerOf(ui.findMonthDelegate(2026, 5)));
        settle(ui.window);
        for (int i = 0; i < 3; ++i) {
            QTest::mouseMove(ui.window, sceneRect(rail).center().toPoint() - QPoint(400 + i, 0));
            settle(ui.window);
        }
        QVERIFY(rail->property("calloutVisible").toBool());
        // Let go once all is at rest: no frame is drawn by itself.
        QSignalSpy frames(ui.window, &QQuickWindow::frameSwapped);
        QTRY_VERIFY_WITH_TIMEOUT((frames.clear(), QTest::qWait(300), frames.isEmpty()), kWorkerMs);
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, sceneRect(rail).center().toPoint() - QPoint(402, 0));
        QTRY_VERIFY(!rail->property("calloutVisible").toBool());
        QTRY_VERIFY(!rail->property("heatmapPeekHovered").toBool()); // which keeps the grid unfolded
        QTRY_COMPARE(rail->property("expandedYear").toInt(), -1);
        ui.backend->goBack(); // from this drag, then the one before
        QTRY_COMPARE(topOf(ui), QString("[2026-05-0]"));
        ui.backend->goBack();
        QTRY_COMPARE(topOf(ui), QString("[2026-12-0]"));
        QCOMPARE(ui.backend->activeView(), QString("search"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineNearbyStopIsMirrored() {
        UiHarness ui;
        searchSolvang(ui, "timeline-nearby-ar", "asset_id LIKE '2019-03-%'", "local_day > 20220000", {}, seedMultiYearCatalog, "ar");
        if (QTest::currentTestFailed())
            return;
        auto *rail = named(ui.root, "scrubberRail");
        QTRY_VERIFY(rail->isVisible() && named(rail, "timelineNearby"));
        settle(ui.window);
        auto *stop = named(rail, "timelineNearby");
        QVERIFY(sceneRect(stop).right() < ui.window->width() / 4.0);
        auto *label = findItem(stop, [](QQuickItem *item) { return item->property("text").isValid(); });
        QCOMPARE(label->property("text").toString(), QString::fromUtf8("في الجوار"));
        QCOMPARE(label->property("effectiveHorizontalAlignment").toInt(), int(Qt::AlignRight));
        click(ui.window, stop);
        QTRY_COMPARE(topOf(ui), QString("[2026-12-0]"));
        QTRY_COMPARE(rail->property("activeYear").toInt(), chitra::kNearbyDay);
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "first photo near the town");
        QVERIFY(ui.snapshot("active"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #992: below the photos with the quoted words come the partial matches, under a heading and with a stop of their
    // own, above the photos near the town.
    void timelineLeadsToThePartialMatches_data() {
        QTest::addColumn<QString>("style");
        QTest::addColumn<char>("layout");
        QTest::newRow("fisheye-days") << "fisheye" << '3';
        QTest::newRow("heatmap-all") << "heatmap" << '4';
    }

    void timelineLeadsToThePartialMatches() {
        QFETCH(QString, style);
        QFETCH(char, layout);
        UiHarness ui;
        // Red ones are of March 2019; the others are green.
        searchSolvang(ui, "timeline-partial-" + style, "asset_id LIKE '2019-03-%' OR asset_id LIKE '2020-05-%'", "local_day > 20260000",
                      catalogBatchSidecar(ui.dir.path()));
        if (QTest::currentTestFailed())
            return;
        SearchWorker worker(ui.dir.filePath("data"));
        for (const auto &[id, text] : {std::pair{"2019-03-0", "festival at the blue harbour"}, {"2019-03-1", "blue harbour festival"}, {"2020-05-3", "blue harbour"},
                                       {"2020-05-1", "harbour festival"}, {"2019-03-2", "blue"}, {"2026-12-4", "blue harbour festival"}, {"2026-12-0", "blue harbour"}})
            worker.writeText(id, text);
        ui.backend->search()->run("solvang \"blue\" \"harbour\" \"festival\"");
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 5, kWorkerMs);
        QTRY_VERIFY(!ui.backend->search()->isRunning());
        pressChar(ui.window, layout);
        if (style == "heatmap")
            pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), style);
        settle(ui.window);

        // Which photos are between the headings, as drawn.
        const auto heading = [&](const QString &text) {
            return findItem(named(ui.root, "gridList"), [&](QQuickItem *item) { return item->isVisible() && item->property("text").toString() == text; });
        };
        auto *partial = heading("Partial matches"), *nearby = heading("Near Solvang");
        QVERIFY(partial && nearby);
        const auto tile = [&](const QString &id) { return sceneRect(ui.visibleTile("icloud|" + id)); };
        for (const char *id : {"2019-03-0", "2019-03-1"}) {
            ui.verifyTileRenderedColor(QString("icloud|") + id, isRedPixel, "a photo with all the words");
            QVERIFY(tile(id).bottom() <= sceneRect(partial).top());
        }
        for (const char *id : {"2020-05-3", "2020-05-1"}) {
            ui.verifyTileRenderedColor(QString("icloud|") + id, isGreenPixel, "a partial match");
            QVERIFY(tile(id).top() >= sceneRect(partial).bottom() && tile(id).bottom() <= sceneRect(nearby).top());
        }
        ui.verifyTileRenderedColor("icloud|2026-12-4", isGreenPixel, "the photo near the town");
        QVERIFY(tile("2026-12-4").top() >= sceneRect(nearby).bottom());

        auto *rail = named(ui.root, "scrubberRail");
        QTRY_VERIFY(rail->isVisible() && named(rail, "timelinePartial") && named(rail, "timelineNearby"));
        auto *stop = named(rail, "timelinePartial"), *last = named(rail, "timelineNearby");
        auto *year = named(rail, style == "heatmap" ? "heatmapYear_2019" : "timelineYear_2019");
        QVERIFY(year && inViewport(stop, rail) && inViewport(last, rail));
        QVERIFY(sceneRect(year).bottom() <= sceneRect(stop).top() && sceneRect(stop).bottom() <= sceneRect(last).top());
        QCOMPARE(QAccessible::queryAccessibleInterface(stop)->text(QAccessible::Name), QString("Partial matches, 2 items"));
        QCOMPARE(findItem(stop, [](QQuickItem *item) { return item->property("text").isValid(); })->property("text").toString(), QString("Partial"));
        const auto focused = [&] { return ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()); };
        const auto active = [&] { return rail->property("activeYear").toInt(); };
        click(ui.window, stop);
        QTRY_COMPARE(active(), chitra::kPartialDay);
        QCOMPARE(focused(), QString("icloud|2020-05-1"));
        QCOMPARE(named(ui.root, "gridArea")->property("activeMonthLabel").toString(), QString("Partial matches"));
        click(ui.window, last);
        QTRY_COMPARE(active(), chitra::kNearbyDay);
        QCOMPARE(focused(), QString("icloud|2026-12-4"));

        // [ and ] stop at each.
        named(ui.root, "gridList")->forceActiveFocus();
        for (const auto &[key, day, id] : {std::tuple{'[', chitra::kPartialDay, "2020-05-1"}, {'[', 2019, "2019-03-0"},
                                           {']', chitra::kPartialDay, "2020-05-1"}, {']', chitra::kNearbyDay, "2026-12-4"}, {']', chitra::kNearbyDay, "2026-12-4"}}) {
            pressChar(ui.window, key);
            QTRY_COMPARE(active(), day);
            QTRY_COMPARE(focused(), QString("icloud|") + id);
        }
        QVERIFY(ui.snapshot("partial"));

        // A stop with the keyboard keeps it when a photo of its group goes, and when one goes whose group has its own stop.
        for (const auto &[gone, name, left] : {std::tuple{"2020-05-3", "timelinePartial", 4}, {"2019-03-0", "timelineNearby", 3},
                                               {"2020-05-1", "timelineNearby", 2}}) {
            named(rail, name)->forceActiveFocus(Qt::TabFocusReason);
            QVERIFY(execCatalog(ui.dir.filePath("data"), QByteArray("UPDATE assets SET is_deleted = 1 WHERE asset_id = '") + gone + "';"));
            ui.backend->refreshNow();
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), left, kWorkerMs);
            settle(ui.window);
            QVERIFY2(named(rail, name) && named(rail, name)->hasActiveFocus(), gone);
        }
        QVERIFY(!named(rail, "timelinePartial"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Without photos nearby, in all photos or a search, nothing is built and the years have the room they had.
    void timelineHasNoNearbyStopWithoutThem() {
        UiHarness ui;
        searchSolvang(ui, "timeline-nearby-none", "local_day BETWEEN 20190000 AND 20210000", "0");
        if (QTest::currentTestFailed())
            return;
        auto *rail = named(ui.root, "scrubberRail");
        const auto verifyNone = [&] {
            QTRY_VERIFY(rail->isVisible());
            QVERIFY(!named(rail, "timelineNearby") && !named(rail, "timelineNearbyDivider"));
            QCOMPARE(rail->property("usableRailHeight").toReal(), rail->height() - 38);
        };
        verifyNone();
        settle(ui.window);
        // The oldest year ends where the rail does.
        QVERIFY(std::abs(sceneRect(named(rail, "timelineYear_2019")).bottom() - (sceneRect(rail).bottom() - 6)) < 1.5);
        ui.backend->setView("all");
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        verifyNone();
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

private:
    // A search for Solvang, California: `own` are its photos, and `around` those of Santa Ynez, 5 km away (SQL).
    static void searchSolvang(UiHarness &ui, const QString &prefix, const QByteArray &own, const QByteArray &around,
                              const QString &sidecar = {},
                              const std::function<bool(const QString &, const QString &)> &seed = seedMultiYearCatalog,
                              const QString &language = "en") {
        QVERIFY(ui.init(prefix, language, false, [&](const QString &dataDir, const QString &rootDir) {
            return seed(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET latitude = 34.596, longitude = -120.138 WHERE " + own + ";"
                                        "UPDATE assets SET latitude = 34.615, longitude = -120.080 WHERE " + around + ";");
        }, sidecar, !sidecar.isEmpty()));
        QTRY_VERIFY(ui.backend->totalCount() > 0);
        chitra::TownNames *towns = ui.backend->townNames();
        QSignalSpy wereNamed(towns, &chitra::TownNames::changed);
        towns->setDelay(0);
        towns->consider();
        QTRY_VERIFY_WITH_TIMEOUT(wereNamed.count() == 1 && towns->isIdle(), kWorkerMs);
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchInput"), kWorkerMs);
        typeText(ui.window, "solvang");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->activeView() == "search" && !ui.backend->property("viewLoading").toBool()
                                     && ui.backend->totalCount() > 0,
                                 kWorkerMs);
        QTRY_VERIFY(!topOf(ui).isEmpty());
        settle(ui.window);
        named(ui.root, "gridArea")->forceActiveFocus(); // out of the field
    }

    // The row at the top of the photos: its first one, or [the first below it] for a heading.
    static QString topOf(const UiHarness &ui) {
        auto *grid = named(ui.root, "gridList");
        QQuickItem *item = nullptr;
        int row = -1;
        QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row), Q_ARG(qreal, 16), Q_ARG(qreal, grid->property("contentY").toReal() + 8));
        QMetaObject::invokeMethod(grid, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, item), Q_ARG(int, row));
        if (!item)
            return {};
        const chitra::PhotoRowModel *model = ui.backend->rowModel();
        const auto shown = model->rowAt(row);
        const QString id = model->compositeKeyAt(shown.startIndex).section('|', 1);
        return shown.isHeader ? '[' + id + ']' : id;
    }

    // The stop's own color, beside its word.
    static QColor stopColor(const UiHarness &ui) {
        ui.window->update();
        const QImage frame = grabScene(ui.window);
        const QRectF rect = sceneRect(named(ui.root, "timelineNearby"));
        return frame.pixelColor((QPointF(rect.right() - 2, rect.center().y()) * frame.devicePixelRatio()).toPoint());
    }

    static bool drawn(const UiHarness &ui, QQuickItem *item, const QColor &color) {
        ui.window->update();
        const QImage part = cropScene(grabScene(ui.window), sceneRect(item).toAlignedRect());
        for (int y = 0; y < part.height(); ++y) {
            for (int x = 0; x < part.width(); ++x) {
                if (sameColor(part.pixelColor(x, y), color, 30))
                    return true;
            }
        }
        return false;
    }
};

CHITRA_TEST_CLASS_IN_PARTS(TimelineUiTests, 2)

#include "ui_tests_timeline.moc"
