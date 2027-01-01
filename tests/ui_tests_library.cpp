// Click-through UI tests: library. Run with `chitra_ui_tests LibraryUiTests [testFunction...]`.
#include <QDrag>
#include "ui_test_support.h"
#include "albumremoval.h"
#include "albumpicker.h"
#include "albumproposal.h"
#include "exportcontroller.h"
#include "infopanel.h"
#include "mapcontroller.h"
#include "uploadcontroller.h"

class LibraryUiTests : public UiTestBase {
    Q_OBJECT

private slots:
    void photosHaveSlightlyRoundedCorners_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark") << "en" << false;
        QTest::newRow("light-rtl") << "ar" << true;
    }

    // #790: photos are rounded a little even where the desktop's windows are square, at every size,
    // and so is the ring round the current one. On the pixels: the photo itself reached its corners.
    void photosHaveSlightlyRoundedCorners() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("photo-corners-%1").arg(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        QCOMPARE(ui.theme->radius(), 0);
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        const QColor page = ui.theme->background();
        const auto isPhoto = [](const QColor &c) { return c.green() > c.red() * 2; };
        QSet<int> radii;
        for (int zoom = 0; zoom < 14; ++zoom) {
            const int radius = gridArea->property("tileRadius").toInt();
            if (!radii.contains(radius)) {
                radii.insert(radius);
                ui.backend->setFocusedIndex(1);
                for (const char *key : {"icloud|2026-12-0", "icloud|2026-12-1", "icloud|2026-12-3", "icloud|2026-12-5"})
                    ui.verifyTileRenderedColor(key, isPhoto, "photo");
                QString wrong;
                QTRY_VERIFY2(([&] {
                    wrong.clear();
                    const QImage frame = grabScene(ui.window);
                    const auto color = [&](const QPointF &p) { return frame.pixelColor((p * frame.devicePixelRatio()).toPoint()); };
                    for (const char *key : {"icloud|2026-12-0", "icloud|2026-12-1", "icloud|2026-12-3", "icloud|2026-12-5"}) {
                        auto *tile = ui.visibleTile(key);
                        if (!tile)
                            return false;
                        const QRectF r = tile->mapRectToScene(tile->boundingRect());
                        const qreal far = r.width() - 1;
                        for (const QPointF &corner : {QPointF(0, 0), QPointF(far, 0), QPointF(0, far), QPointF(far, far)}) {
                            const QColor c = color(r.topLeft() + corner);
                            const int off = qAbs(c.red() - page.red()) + qAbs(c.green() - page.green()) + qAbs(c.blue() - page.blue());
                            if (off > 90)
                                wrong += QStringLiteral("%1 corner %2,%3 is %4; ").arg(key).arg(corner.x()).arg(corner.y()).arg(c.name());
                        }
                        if (tile->property("isFocused").toBool())
                            continue; // the ring is on its edges
                        for (const QPointF &edge : {QPointF(far / 3, 0), QPointF(0, far / 3), QPointF(far, far / 3), QPointF(far / 3, far)}) {
                            if (!isPhoto(color(r.topLeft() + edge)))
                                wrong += QStringLiteral("%1 edge %2,%3 is %4; ").arg(key).arg(edge.x()).arg(edge.y()).arg(color(r.topLeft() + edge).name());
                        }
                    }
                    return wrong.isEmpty();
                })(), qPrintable(QStringLiteral("radius %1: %2").arg(radius).arg(wrong)));
            }
            pressChar(ui.window, '-');
        }
        QVERIFY2(radii.size() >= 2 && !radii.contains(0), "the corners shrink with the photos and never go");
        QVERIFY(ui.warnings.isEmpty());
    }

    // The "N new" badge and dots mean "not looked at yet": they outlive the look itself, go on the
    // next view change or window focus, and come back only for photos that arrive later.
    void newPhotosClearOnceSeen() {
        QTemporaryDir script;
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("new-photos", "en", false, seedOneNewPhoto, catalogBatchSidecar(script.path()), true));
        const QString dataDir = ui.dir.filePath("data");
        const auto isNew = [&](const QString &key) {
            auto *tile = ui.visibleTile(key);
            return tile && tile->property("isNew").toBool();
        };
        const QString first = QStringLiteral("icloud|2026-12-0");
        auto *badge = named(ui.root, "newPhotosBadge");
        auto *grid = named(ui.root, "gridList");
        auto *timer = ui.window->findChild<QObject *>("newestSeenTimer");
        QVERIFY(badge && grid && timer);
        QTRY_VERIFY(badge->isVisible());
        QCOMPARE(badge->property("text").toString(), QString("1 new"));
        QTRY_VERIFY(isNew(first));
        QVERIFY(!isNew("icloud|2026-12-1"));
        // The dot is drawn on the new photo's tile, and on no other.
        auto *dot = ui.visibleTile(first)->findChild<QQuickItem *>("tileNewDot");
        QVERIFY(dot && dot->isVisible() && dot->width() > 0 && inViewport(dot, ui.visibleTile(first)));
        QVERIFY(!ui.visibleTile("icloud|2026-12-1")->findChild<QQuickItem *>("tileNewDot"));
        QCOMPARE(storedNewCutoff(dataDir), 1000); // launching alone doesn't count as looking
        QVERIFY(ui.snapshot("badge"));

        // Seen after a moment at the top: saved at once, still marked during this visit.
        QTRY_VERIFY(!ui.backend->hasUnseenNewPhotos());
        QTRY_COMPARE(storedNewCutoff(dataDir), 2000);
        QVERIFY(badge->isVisible() && isNew(first));
        QVERIFY2(!timer->property("running").toBool(), "the timer must not run with nothing left to see");

        timer->setProperty("interval", 500); // the rest needs the order of events, not the real wait

        // Leaving the view takes the marks away, and they stay away.
        ui.backend->setView("favorites");
        QVERIFY(!badge->isVisible());
        QTRY_COMPARE(ui.backend->totalCount(), 108);
        ui.backend->setView("all");
        QTRY_VERIFY(ui.visibleTile(first));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QVERIFY(!badge->isVisible() && !isNew(first));

        // One that arrives while scrolled back in time stays new until its place is on screen.
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(ui.visibleTile("icloud|2018-01-5"));
        QVERIFY(addNewestPhoto(dataDir, "later", 16, 3000));
        ui.backend->refreshNow();
        QTRY_VERIFY(badge->isVisible());
        QCOMPARE(badge->property("text").toString(), QString("1 new"));
        QTest::qWait(timer->property("interval").toInt() + 300);
        QVERIFY(ui.backend->hasUnseenNewPhotos());
        QCOMPARE(storedNewCutoff(dataDir), 2000);

        click(ui.window, badge);
        QTRY_VERIFY(isNew("icloud|later"));
        QVERIFY(!isNew(first));
        QTRY_COMPARE(storedNewCutoff(dataDir), 3000);
        QVERIFY(badge->isVisible());

        // Another arrives after the look, then the window is focused again: only it is new.
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(!ui.visibleTile("icloud|later"));
        QVERIFY(addNewestPhoto(dataDir, "latest", 17, 4000));
        ui.backend->refreshNow();
        QTRY_COMPARE(badge->property("text").toString(), QString("2 new"));
        ui.backend->onWindowActivated();
        QTRY_COMPARE(badge->property("text").toString(), QString("1 new"));
        pressKey(ui.window, Qt::Key_Home);
        QTRY_VERIFY(isNew("icloud|latest"));
        QVERIFY(!isNew("icloud|later"));
        QTRY_COMPARE(storedNewCutoff(dataDir), 4000);
        ui.backend->onWindowActivated();
        QVERIFY(!badge->isVisible() && !isNew("icloud|latest"));

        // One that arrives with the top on screen is shown there, and seen.
        QVERIFY(grid->property("atYBeginning").toBool());
        QVERIFY(addNewestPhoto(dataDir, "live", 18, 5000));
        ui.backend->refreshNow();
        QTRY_VERIFY(isNew("icloud|live"));
        QTRY_COMPARE(storedNewCutoff(dataDir), 5000);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q28: Media Types rows appear only for kinds the library has; a click or the keyboard
    // opens one, and the grid then holds exactly those photos (checked by pixels too).
    void mediaTypeRowsOpenTheirPhotos() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("media-types", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaPanorama)
                                            + " WHERE asset_id IN ('2019-03-0', '2019-03-1', '2019-03-2');"
                                              "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaScreenshot)
                                            + " WHERE asset_id = '2020-01-0';");
        }));
        QTRY_VERIFY(named(ui.root, "mediaTypesHeading")->isVisible());
        click(ui.window, named(ui.root, "mediaTypesHeading"));
        QTRY_VERIFY(named(ui.root, "mediaType_panoramas")->isVisible());
        QVERIFY(named(ui.root, "mediaType_screenshots")->isVisible());
        QVERIFY(!named(ui.root, "mediaType_portrait")->isVisible()); // no Portrait photos, no row
        QVERIFY(!named(ui.root, "mediaType_videos")->isVisible());
        settle(ui.window);
        QCOMPARE(named(ui.root, "mediaType_screenshots")->y() - named(ui.root, "mediaType_panoramas")->y(),
                 named(ui.root, "mediaType_panoramas")->height() + named(ui.root, "mediaType_panoramas")->parentItem()->property("spacing").toReal());

        click(ui.window, named(ui.root, "mediaType_panoramas"));
        QCOMPARE(ui.backend->activeView(), QString("panoramas"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Panoramas"));
        QVERIFY(named(ui.root, "mediaType_panoramas")->property("isActive").toBool());
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "panorama tile red");
        QVERIFY(ui.snapshot("panoramas"));

        // Keyboard: Tab moves to the next row; Return opens it and hands focus to the grid,
        // so Return again opens the photo rather than reopening the view. Alt+Left goes back.
        named(ui.root, "mediaType_panoramas")->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(named(ui.root, "mediaType_screenshots")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(ui.backend->activeView(), QString("screenshots"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(ui.backend->rowModel()->assetAt(0).value("assetId").toString(), QString("2020-01-0"));
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Screenshots"));
        QVERIFY(named(ui.root, "gridArea")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("2020-01-0"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QCOMPARE(ui.backend->activeView(), QString("panoramas"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);

        // New counts keep the focused row alive (the rows' model is fixed), so focus stays put.
        auto *screenshots = named(ui.root, "mediaType_screenshots");
        screenshots->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(addNewestPhoto(ui.dir.filePath("data"), "new-screenshot", 18, 5000));
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE assets SET media_kinds = "
                                                         + QByteArray::number(chitra::MediaScreenshot)
                                                         + " WHERE asset_id = 'new-screenshot';"));
        ui.backend->setView("all"); // a full load, which reads the counts again
        QTRY_COMPARE(screenshots->property("count").toInt(), 2);
        QCOMPARE(named(ui.root, "mediaType_screenshots"), screenshots);
        QVERIFY(screenshots->hasActiveFocus());

        // A row that sync empties hides, and gives its focus to the grid: a hidden row
        // must not keep Return (or block the grid's shortcuts).
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE assets SET media_kinds = 0"
                                                     " WHERE asset_id IN ('2020-01-0', 'new-screenshot');"));
        ui.backend->setView("panoramas");
        QTRY_VERIFY(!screenshots->isVisible());
        QVERIFY(!screenshots->hasActiveFocus());
        QVERIFY(named(ui.root, "gridArea")->hasActiveFocus());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void focusedSidebarRowScrollsIntoView() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("sidebar-reveal", "en", false, [](const QString &dataDir, const QString &rootDir) {
            if (!seedMultiYearCatalog(dataDir, rootDir))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            for (int i = 0; i < 10; ++i) // enough below the media types to scroll them away
                db.upsertAlbum({"icloud", QStringLiteral("alb-%1").arg(i), "PrimarySync", "album",
                                QStringLiteral("Album %1").arg(i), "", i, true, "", 0});
            return execCatalog(dataDir, "UPDATE assets SET media_kinds = 511;"); // every type
        }));
        ui.window->resize(QSize(900, 480)); // the supported minimum height
        QTRY_COMPARE(ui.window->size(), QSize(900, 480));
        auto *scroll = named(ui.root, "sidebarScroll");
        QTRY_VERIFY(scroll->height() < 400);
        ui.backend->setMediaTypesOpen(true);
        auto *first = named(ui.root, "mediaType_videos");
        auto *last = named(ui.root, "mediaType_animated");
        QTRY_VERIFY(last->isVisible());
        QTRY_VERIFY(scroll->property("contentHeight").toReal() > scroll->height());
        const auto onScreen = [&](QQuickItem *row) {
            const QRectF r = row->mapRectToItem(scroll, QRectF(0, 0, row->width(), row->height()));
            return r.top() >= 0 && r.bottom() <= scroll->height();
        };
        settle(ui.window);
        scroll->setProperty("contentY", 0);
        QVERIFY(!onScreen(last));
        last->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(onScreen(last));
        scroll->setProperty("contentY", scroll->property("contentHeight").toReal() - scroll->height());
        QVERIFY(!onScreen(first));
        first->forceActiveFocus(Qt::BacktabFocusReason);
        QTRY_VERIFY(onScreen(first));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q28: Recently Added (Library) and Edited (Utilities) open their photos, by click and by
    // keyboard; Utilities only shows once something is edited.
    void recentlyAddedAndEditedRowsOpenTheirPhotos() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("recent-edited", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET added_epoch_ms = "
                                            + QByteArray::number(QDateTime::currentMSecsSinceEpoch())
                                            + " WHERE asset_id IN ('2019-03-0', '2019-03-1', '2019-03-2');"
                                              "UPDATE assets SET has_adjustments = 1 WHERE asset_id = '2020-01-0';");
        }));
        auto *recent = named(ui.root, "navRecent");
        auto *edited = named(ui.root, "navEdited");
        QVERIFY(recent && edited);
        QTRY_COMPARE(recent->property("count").toInt(), 3);
        QTRY_VERIFY(named(ui.root, "utilitiesHeading")->isVisible());
        click(ui.window, named(ui.root, "utilitiesHeading"));
        QTRY_VERIFY(edited->isVisible());

        click(ui.window, recent);
        QCOMPARE(ui.backend->activeView(), QString("recent"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Recently Added"));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "recently added tile red");
        QVERIFY(ui.snapshot("recent"));

        // Edited by keyboard: a focused row owns Return, not the grid's open-photo shortcut.
        edited->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(ui.backend->activeView(), QString("edited"));
        QVERIFY(!ui.backend->viewerOpen());
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(ui.backend->rowModel()->assetAt(0).value("assetId").toString(), QString("2020-01-0"));
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Edited"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Recently Deleted (#24): its sidebar row, the deleted photos iCloud still holds, days
    // remaining only where iCloud gave a believable date, and nothing in it can be changed.
    void recentlyDeletedRowShowsDeletedPhotosReadOnly() {
        UiHarness ui;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        // Noon twelve days from now is twelve calendar days away at any time of day.
        const qint64 expiry = QDateTime(QDate::currentDate().addDays(12), QTime(12, 0)).toMSecsSinceEpoch();
        QVERIFY(ui.init("recently-deleted", "en", false, [expiry](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir,
                    "UPDATE assets SET is_deleted = 1 WHERE asset_id IN ('2019-03-0', '2019-03-1', '2019-03-2', '2020-01-0');"
                    // iCloud still holds three of them; 2019-03-2 is gone for good.
                    "UPDATE assets SET in_recently_deleted = 1 WHERE asset_id IN ('2019-03-0', '2019-03-1', '2020-01-0');"
                    "UPDATE assets SET expunge_epoch_ms = " + QByteArray::number(expiry) + " WHERE asset_id = '2019-03-0';"
                    // A date in the past is not a removal time: no number for it.
                    "UPDATE assets SET expunge_epoch_ms = 1500000000000 WHERE asset_id = '2020-01-0';");
        }, script, true));
        QTRY_VERIFY(ui.backend->canDelete() && ui.backend->canFavorite());
        auto *row = named(ui.root, "navRecentlyDeleted");
        QVERIFY(row);
        QTRY_COMPARE(row->property("count").toInt(), 3);
        QTRY_VERIFY(named(ui.root, "utilitiesHeading")->isVisible());
        click(ui.window, named(ui.root, "utilitiesHeading"));
        QTRY_VERIFY(row->isVisible());
        const int allPhotos = ui.backend->totalCount();
        QVERIFY(allPhotos > 600);

        click(ui.window, row);
        QCOMPARE(ui.backend->activeView(), QString("deleted"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Recently Deleted"));
        QStringList ids;
        for (int i = 0; i < 3; ++i)
            ids << ui.backend->rowModel()->assetAt(i).value("assetId").toString();
        QCOMPARE(ids, QStringList({"2020-01-0", "2019-03-0", "2019-03-1"}));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "deleted March 2019 tile red");
        // An ordinary grid: the timeline rail stays beside it.
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail && rail->isVisible() && rail->width() > 0);

        const auto badgeText = [&](const QString &key) -> QString {
            QQuickItem *tile = ui.visibleTile(key);
            if (!tile)
                return QStringLiteral("<no tile>");
            auto *text = tile->findChild<QQuickItem *>("tileDaysLeftText");
            return text && text->isVisible() ? text->property("text").toString() : QString();
        };
        QTRY_COMPARE(badgeText("icloud|2019-03-0"), QString("12 days"));
        QCOMPARE(badgeText("icloud|2019-03-1"), QString()); // iCloud gave no date
        QCOMPARE(badgeText("icloud|2020-01-0"), QString()); // nor one that makes sense
        auto *badge = ui.visibleTile("icloud|2019-03-0")->findChild<QQuickItem *>("tileDaysLeftBadge");
        QVERIFY(badge && inViewport(badge, ui.visibleTile("icloud|2019-03-0")));
        QVERIFY(ui.snapshot("grid"));

        // Read-only: Del, Backspace and F do nothing, and the menu offers neither.
        ui.backend->setFocusedIndex(1);
        pressKey(ui.window, Qt::Key_Delete);
        pressKey(ui.window, Qt::Key_Backspace);
        pressKey(ui.window, Qt::Key_F);
        QTest::qWait(100);
        QVERIFY(!popupOpen(ui, "deleteDialog"));
        QVERIFY(!QFile::exists(ui.dir.filePath("favorite.commands")));
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        for (const char *item : {"contextMenuItem_delete", "contextMenuItem_favorite"})
            QVERIFY2(!named(ui.root, item) || !named(ui.root, item)->isVisible(), item);
        // What only reads the photo stays: iCloud still holds it.
        for (const char *item : {"contextMenuItem_openWith", "contextMenuItem_copy", "contextMenuItem_export"})
            QVERIFY2(named(ui.root, item) && named(ui.root, item)->isVisible(), item);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        // The viewer opens it, and offers no delete there either.
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("2019-03-0"));
        pressKey(ui.window, Qt::Key_Delete);
        QTest::qWait(100);
        QVERIFY(!popupOpen(ui, "deleteDialog"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // The same keys do work outside it: the checks above weren't passing for want of a sidecar.
        click(ui.window, named(ui.root, "navAll"));
        QTRY_COMPARE(ui.backend->totalCount(), allPhotos);
        ui.backend->setFocusedIndex(0);
        const QString deleted = ui.backend->rowModel()->assetAt(0).value("assetId").toString();
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
        // A photo deleted here joins the view at once, without a date until a sync brings one.
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
        QTRY_COMPARE(row->property("count").toInt(), 4);
        click(ui.window, row);
        QTRY_COMPARE(ui.backend->totalCount(), 4);
        QCOMPARE(ui.backend->rowModel()->assetAt(0).value("assetId").toString(), deleted);
        QTRY_COMPARE(badgeText("icloud|" + deleted), QString());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void newPhotosBadgeJumpsFromAnyView() {
        UiHarness ui;
        QVERIFY(ui.init("new-photos-jump", "en", false, seedOneNewPhoto));
        QVERIFY(keepNewPhotosUnseen(ui.window));
        const QString first = QStringLiteral("icloud|2026-12-0");
        auto *badge = named(ui.root, "newPhotosBadge");
        QVERIFY(badge);

        // Months shows no photo of its own at the top, so nothing counts as seen there.
        ui.backend->setGridGranularity("months");
        QTRY_VERIFY(!ui.visibleTile(first));
        auto *timer = ui.window->findChild<QObject *>("newestSeenTimer");
        QVERIFY(timer && !timer->property("running").toBool());
        click(ui.window, badge);
        QCOMPARE(ui.backend->gridGranularity(), QString("all"));
        QTRY_VERIFY(ui.visibleTile(first));

        // From another view, by keyboard: Return presses the badge, it doesn't open a photo.
        ui.backend->setView("favorites");
        QTRY_VERIFY(badge->isVisible());
        QVERIFY(!timer->property("running").toBool());
        badge->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(!ui.backend->viewerOpen());
        QTRY_VERIFY(ui.visibleTile(first));
        timer->setProperty("interval", 100);
        QTRY_COMPARE(storedNewCutoff(ui.dir.filePath("data")), 2000);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void newPhotosBadgeSpaceDoesNotOpenViewer() {
        UiHarness ui;
        QVERIFY(ui.init("new-photos-space", "en", false, seedOneNewPhoto));
        auto *badge = named(ui.root, "newPhotosBadge");
        QVERIFY(badge);
        ui.backend->setView("favorites");
        QTRY_VERIFY(badge->isVisible());
        badge->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Space);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(!ui.backend->viewerOpen());
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 2. Multi-select, batch export, toast dismiss, viewer prev/next/copy/export-original, back.
    void selectionViewerClipboardAndExport() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("workflow-viewer-export", "en", false, seedMultiYearCatalog));

        auto *marchItem = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(marchItem);
        click(ui.window, marchItem);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0"));
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-2"));

        // Click -> Shift+Click (3 selected) -> Ctrl+Click middle (2 selected)
        click(ui.window, ui.visibleTile("icloud|2019-03-0"));
        const int firstIndex = ui.backend->focusedIndex();
        click(ui.window, ui.visibleTile("icloud|2019-03-2"), Qt::ShiftModifier);
        QCOMPARE(ui.backend->selectedCount(), 3);
        QVERIFY(ui.backend->isSelected(firstIndex));
        QVERIFY(ui.backend->isSelected(firstIndex + 1));
        QVERIFY(ui.backend->isSelected(firstIndex + 2));

        click(ui.window, ui.visibleTile("icloud|2019-03-1"), Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 2);
        QVERIFY(!ui.backend->isSelected(firstIndex + 1));

        auto *selLabel = named(ui.root, "selectionCountLabel");
        auto *exportBtn = named(ui.root, "exportButton");
        QVERIFY(selLabel && selLabel->isVisible());
        QVERIFY(exportBtn && exportBtn->isVisible());
        QCOMPARE(exportBtn->property("tip").toString(), QString("Export 2 Photos…"));

        // Click it -> opens Export dialog, choose PNG and confirm -> verify 2 actual PNG files written to disk!
        const QString batchDir = ui.dir.filePath("exported-batch");
        QVERIFY(QDir().mkpath(batchDir));
        ui.picker.enqueueDirectory(batchDir);
        click(ui.window, exportBtn);
        QTRY_VERIFY(ui.window->findChild<QObject *>("exportDialog")->property("opened").toBool());
        click(ui.window, named(ui.root, "exportFormat_png"));
        click(ui.window, named(ui.root, "exportConfirmButton"));
        QTRY_VERIFY(QFileInfo::exists(QDir(batchDir).filePath("2019-03-0.png")));
        QTRY_VERIFY(QFileInfo::exists(QDir(batchDir).filePath("2019-03-2.png")));
        QImage batchImg(QDir(batchDir).filePath("2019-03-0.png"));
        QVERIFY(!batchImg.isNull());
        QCOMPARE(batchImg.pixelColor(48, 36), QColor("#d02040"));

        // Verify notice toast appears and Dismiss button clears it.
        auto *toast = named(ui.root, "noticeToast");
        QTRY_VERIFY(toast && toast->isVisible());
        click(ui.window, named(ui.root, "toastDismissButton"));
        QTRY_VERIFY(!toast->isVisible());

        // Escape clears selection.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(ui.backend->selectedCount(), 0);

        // Double-click opens full-window viewer.
        doubleClick(ui.window, ui.visibleTile("icloud|2019-03-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2019-03-0.png"));
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(viewerImg);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        {
            QSignalSpy viewerRendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(viewerRendered.wait(2000));
        }

        // Click viewer Next (›) and Prev (‹) buttons.
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2019-03-1.png"));
        click(ui.window, named(ui.root, "viewerPrevButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2019-03-0.png"));
        QTest::qWait(50);

        // Click viewer Copy button -> verify clipboard pixels -> dismiss toast.
        QGuiApplication::clipboard()->clear();
        click(ui.window, named(ui.root, "viewerCopyButton"));
        QTRY_VERIFY(!QGuiApplication::clipboard()->image().isNull());
        QCOMPARE(QGuiApplication::clipboard()->image().pixelColor(48, 36), QColor("#d02040"));
        QVERIFY(ui.snapshot("viewer"));
        QTRY_VERIFY(toast->isVisible());
        click(ui.window, named(ui.root, "toastDismissButton"));
        QTRY_VERIFY(!toast->isVisible());

        // Click viewer Export -> opens Export dialog, choose PNG and confirm -> real PNG written to disk!
        const QString singleExport = ui.dir.filePath("exported-single.png");
        ui.picker.enqueueSaveFile(singleExport);
        click(ui.window, named(ui.root, "viewerExportButton"));
        QTRY_VERIFY(ui.window->findChild<QObject *>("exportDialog")->property("opened").toBool());
        click(ui.window, named(ui.root, "exportFormat_png"));
        click(ui.window, named(ui.root, "exportConfirmButton"));
        QTRY_VERIFY(QFileInfo::exists(singleExport));
        QImage singleImg(singleExport);
        QVERIFY(!singleImg.isNull());
        QCOMPARE(singleImg.pixelColor(48, 36), QColor("#d02040"));

        // Click Back -> closes viewer.
        click(ui.window, named(ui.root, "viewerBackButton"));
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q48: the viewer's controls are icons. Each does what its text button did, and More opens
    // the photo's context menu under itself, over nothing but the viewer.
    void viewerIconButtonsActOnThePhoto_data() {
        QTest::addColumn<QString>("language");
        QTest::newRow("en") << "en";
        QTest::newRow("ar") << "ar";
    }

    void viewerIconButtonsActOnThePhoto() {
        QFETCH(QString, language);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("viewer-icons-" + language, language, false, seedMultiYearCatalog));
        QTRY_VERIFY(ui.backend->totalCount() > 0);
        ui.backend->openViewer(ui.backend->rowModel()->indexForKey("icloud|2019-03-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        const QString key = ui.backend->viewerAsset().value("compositeKey").toString();
        auto *canvas = named(ui.root, "viewerCanvas");
        auto *copy = named(ui.root, "viewerCopyButton");
        auto *exportButton = named(ui.root, "viewerExportButton");
        auto *info = named(ui.root, "viewerInfoButton");
        auto *more = named(ui.root, "viewerMoreButton");
        auto *menu = ui.window->findChild<QObject *>("contextMenu");
        QVERIFY(canvas && copy && exportButton && info && more && menu);
        QTRY_VERIFY(more->isVisible() && more->width() > 0);
        settle(ui.window);
        for (auto *button : {copy, exportButton, info, more}) {
            QVERIFY(!QAccessible::queryAccessibleInterface(button)->text(QAccessible::Name).isEmpty());
            // The icon has the whole button, so it sits in its middle.
            auto *glyph = button->property("contentItem").value<QQuickItem *>();
            QVERIFY(glyph);
            QCOMPARE(glyph->mapRectToItem(button, QRectF(0, 0, glyph->width(), glyph->height())), button->boundingRect());
        }

        QGuiApplication::clipboard()->clear();
        click(ui.window, copy);
        QTRY_VERIFY(!QGuiApplication::clipboard()->image().isNull());
        const QColor photo = QGuiApplication::clipboard()->image().pixelColor(48, 36);
        QCOMPARE(photo, QColor("#d02040"));

        const QString exported = ui.dir.filePath("from-icon.png");
        ui.picker.enqueueSaveFile(exported);
        click(ui.window, exportButton);
        QTRY_VERIFY(ui.window->findChild<QObject *>("exportDialog")->property("opened").toBool());
        click(ui.window, named(ui.root, "exportFormat_png"));
        click(ui.window, named(ui.root, "exportConfirmButton"));
        QTRY_VERIFY(QFileInfo::exists(exported));
        QTRY_COMPARE(QImage(exported).pixelColor(48, 36), photo);

        QVERIFY(!info->property("checked").toBool());
        click(ui.window, info);
        QTRY_VERIFY(ui.backend->info()->isOpen());
        QVERIFY(info->property("checked").toBool());
        click(ui.window, info);
        QTRY_VERIFY(!ui.backend->info()->isOpen());

        // More: under its button, ending where it ends, inside the window, moving nothing.
        settle(ui.window);
        const QRectF photoBefore = canvas->mapRectToScene(canvas->boundingRect());
        const QRectF button = more->mapRectToScene(more->boundingRect());
        click(ui.window, more);
        QTRY_VERIFY(menu->property("opened").toBool());
        settle(ui.window);
        auto *surface = menu->property("contentItem").value<QQuickItem *>();
        QVERIFY(surface);
        const QRectF menuRect = surface->mapRectToScene(surface->boundingRect());
        QVERIFY(QRectF(0, 0, ui.window->width(), ui.window->height()).contains(menuRect));
        QVERIFY(menuRect.top() >= button.bottom());
        const qreal padding = menu->property("padding").toReal();
        if (language == "ar")
            QVERIFY(qAbs(menuRect.left() - padding - qMax(8.0, button.left())) <= 1);
        else
            QVERIFY(qAbs(menuRect.right() + padding - qMin(ui.window->width() - 8.0, button.right())) <= 1);
        QCOMPARE(canvas->mapRectToScene(canvas->boundingRect()), photoBefore);
        QVERIFY(ui.snapshot("menu"));

        const auto entries = [&] {
            QStringList ids;
            const QVariant value = menu->property("normalizedItems");
            const QVariantList list = value.canConvert<QJSValue>() ? value.value<QJSValue>().toVariant().toList() : value.toList();
            for (const QVariant &entry : list)
                ids << entry.toMap().value("id").toString();
            return ids;
        };
        const QStringList fromMore = entries();
        QVERIFY(fromMore.contains("export") && fromMore.contains("openWith"));

        // The button toggles it; Escape and a click elsewhere close it, leaving the viewer open.
        for (const char *route : {"button", "escape", "outside"}) {
            if (!menu->property("opened").toBool())
                click(ui.window, more);
            QTRY_VERIFY2(menu->property("opened").toBool(), route);
            if (qstrcmp(route, "button") == 0)
                click(ui.window, more);
            else if (qstrcmp(route, "escape") == 0)
                pressKey(ui.window, Qt::Key_Escape);
            else
                clickPlaced(ui.window, canvas);
            QTRY_VERIFY2(!menu->property("visible").toBool(), route);
            settle(ui.window);
            QVERIFY2(!menu->property("visible").toBool(), route);
            QVERIFY2(ui.backend->viewerOpen(), route);
        }

        // Its entries act on the photo, as from a right-click.
        click(ui.window, more);
        QTRY_VERIFY(menu->property("opened").toBool());
        clickNamed(ui.window, ui.root->window()->contentItem(), "contextMenuItem_info");
        QTRY_VERIFY(ui.backend->info()->isOpen());
        QGuiApplication::clipboard()->clear();
        click(ui.window, more);
        QTRY_VERIFY(menu->property("opened").toBool());
        clickNamed(ui.window, ui.root->window()->contentItem(), "contextMenuItem_copy");
        QTRY_VERIFY(!QGuiApplication::clipboard()->image().isNull());
        QCOMPARE(QGuiApplication::clipboard()->image().pixelColor(48, 36), photo);
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), key);

        // A right-click still opens it at the pointer.
        rightClick(ui.window, canvas);
        QTRY_VERIFY(menu->property("opened").toBool());
        settle(ui.window);
        QCOMPARE(entries(), fromMore); // the menu More opens is this one
        const QRectF atPointer = surface->mapRectToScene(surface->boundingRect());
        const QPointF centre = canvas->mapRectToScene(canvas->boundingRect()).center();
        QVERIFY(qAbs((language == "ar" ? atPointer.right() + padding : atPointer.left() - padding) - centre.x()) <= 2);
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #2: a plain mouse drag on a tile drags it out (no modifier), a selected tile drags the
    // selection, a drag is not a click and never scrolls the grid, and the viewer drags its photo.
    void plainDragOnTileDragsPhotosOut() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("workflow-drag-out", "en", false, seedMultiYearCatalog));
        QList<QStringList> launched;
        ui.backend->setDragLauncher([&](const QList<QUrl> &urls, const QImage &) {
            QStringList names;
            for (const QUrl &url : urls)
                names << QFileInfo(url.toLocalFile()).fileName();
            launched << names;
        });

        auto *marchItem = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(marchItem);
        click(ui.window, marchItem);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0"));
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-2"));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        const qreal contentY = grid->property("contentY").toReal();

        // A downloaded photo goes out as a staged copy under its catalog filename.
        QPoint end = pressAndDrag(ui.window, ui.visibleTile("icloud|2019-03-1"), QPoint(60, 40));
        QTRY_COMPARE(launched.size(), 1);
        QCOMPARE(launched.at(0), QStringList({"2019-03-1.png"}));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QCOMPARE(grid->property("contentY").toReal(), contentY);
        QCOMPARE(ui.backend->selectedCount(), 0);
        QVERIFY(!ui.backend->dragOutPreparing());

        click(ui.window, ui.visibleTile("icloud|2019-03-0"), Qt::ControlModifier);
        click(ui.window, ui.visibleTile("icloud|2019-03-2"), Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 2);
        end = pressAndDrag(ui.window, ui.visibleTile("icloud|2019-03-2"), QPoint(-50, 30));
        QTRY_COMPARE(launched.size(), 2);
        QCOMPARE(launched.at(1).size(), 2);
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QCOMPARE(ui.backend->selectedCount(), 2);
        QCOMPARE(grid->property("contentY").toReal(), contentY);

        // A plain click drags nothing: it takes the photo into the selection.
        click(ui.window, ui.visibleTile("icloud|2019-03-1"));
        QCOMPARE(ui.backend->selectedCount(), 3);
        QCOMPARE(launched.size(), 2);
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->selectedCount(), 0);

        doubleClick(ui.window, ui.visibleTile("icloud|2019-03-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(viewerImg);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        ui.window->update();
        // Width is source pixels; the on-screen size is width * scale (zoom transform).
        QTRY_VERIFY(viewerImg->width() * viewerImg->scale() > 100
                    && viewerImg->height() * viewerImg->scale() > 100);
        end = pressAndDrag(ui.window, viewerImg, QPoint(80, 20));
        QTRY_COMPARE(launched.size(), 3);
        QCOMPARE(launched.at(2), QStringList({"2019-03-0.png"}));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #2: while an uncached photo downloads, a placeholder with its thumbnail follows the pointer
    // (with a count for a selection); releasing early hides it and says to drag again.
    void dragOutPlaceholderWhileDownloading() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        // A signed-in sidecar that never answers, so the display JPEGs these drags ask for
        // stay downloading.
        const QString fakeSync = fakeSidecar(ui.dir.path(), "serve(auth_resume=lambda msg: auth(apple_id='qa@example.com'))\n");
        QVERIFY(!fakeSync.isEmpty());
        QVERIFY(ui.init("workflow-drag-out-wait", "en", false, seedCachedICloudPhotos, fakeSync, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        int launches = 0;
        ui.backend->setDragLauncher([&](const QList<QUrl> &, const QImage &) { ++launches; });
        QTRY_VERIFY(ui.visibleTile("icloud|cloud-0"));
        QTRY_VERIFY(ui.visibleTile("icloud|cloud-1"));

        auto *ghost = named(ui.root, "dragOutGhost");
        auto *badge = named(ui.root, "dragOutGhostBadge");
        QVERIFY(ghost && badge);
        QPoint end = pressAndDrag(ui.window, ui.visibleTile("icloud|cloud-0"), QPoint(70, 50));
        QVERIFY(ui.backend->dragOutPreparing());
        QTRY_VERIFY(ghost->isVisible());
        QVERIFY(!badge->isVisible());
        const QPointF ghostCenter = ghost->mapToScene(QPointF(ghost->width() / 2, ghost->height() / 2));
        QVERIFY2(QLineF(ghostCenter, end).length() < 2, qPrintable(QStringLiteral("ghost at %1,%2").arg(ghostCenter.x()).arg(ghostCenter.y())));
        {
            // The cached thumbnail is blue: the placeholder shows it, not an empty card. It
            // loads off the GUI thread, so the card is empty until it arrives.
            auto *ghostImage = named(ui.root, "dragOutGhostImage");
            QVERIFY(ghostImage);
            QTRY_COMPARE(ghostImage->property("status").toInt(), 1);
            const QImage frame = grabScene(ui.window);
            const qreal dpr = frame.devicePixelRatio();
            const QPointF probe = ghost->mapToScene(QPointF(22, 22)) * dpr;
            const QColor c = frame.pixelColor(probe.toPoint());
            QVERIFY2(c.blue() > c.red() + 40 && c.blue() > c.green() + 20, qPrintable(c.name()));
        }
        QVERIFY(ui.snapshot("drag-placeholder"));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QTRY_VERIFY(!ghost->isVisible());
        QVERIFY(!ui.backend->dragOutPreparing());
        QVERIFY(ui.backend->noticeMessage().contains("Still downloading"));

        click(ui.window, ui.visibleTile("icloud|cloud-0"), Qt::ControlModifier);
        click(ui.window, ui.visibleTile("icloud|cloud-1"), Qt::ControlModifier);
        end = pressAndDrag(ui.window, ui.visibleTile("icloud|cloud-1"), QPoint(40, 60));
        QTRY_VERIFY(ghost->isVisible());
        QVERIFY(badge->isVisible());
        auto *countLabel = badge->childItems().value(0);
        QVERIFY(countLabel);
        QCOMPARE(countLabel->property("text").toString(), QString("2"));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QTRY_VERIFY(!ghost->isVisible());
        QCOMPARE(launches, 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #152: when one photo of an export fails to download, the toast says so after the others
    // succeed, until it is dismissed.
    void exportFailureStaysInToast() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString fakeSync = fakeSidecar(ui.dir.path(), R"PY(
def fetch(msg):
    if msg['tier'] != 'original':
        return
    for asset in msg['asset_ids']:
        if asset == 'cloud-0':
            emit('asset_failed', asset_id=asset, tier='original', reason='Download returned no data')
            continue
        rel = f'originals/dd/ee/{asset}.heic'
        (cache / rel).parent.mkdir(parents=True, exist_ok=True)
        (cache / rel).write_bytes(asset.encode())
        emit('asset_ready', asset_id=asset, tier='original', cache_key='icloud|' + asset, rel_path=rel)
serve(auth_resume=lambda msg: auth(apple_id='qa@example.com'), fetch_assets=fetch)
)PY");
        QVERIFY(!fakeSync.isEmpty());
        QVERIFY(ui.init("workflow-export-failure", "en", false, seedCachedICloudPhotos, fakeSync, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        for (const char *id : {"icloud|cloud-0", "icloud|cloud-1", "icloud|cloud-2"}) {
            QTRY_VERIFY(ui.visibleTile(id));
            click(ui.window, ui.visibleTile(id), Qt::ControlModifier);
        }
        const QString out = ui.dir.filePath("exported");
        QVERIFY(QDir().mkpath(out));
        ui.picker.enqueueDirectory(out);
        click(ui.window, named(ui.root, "exportButton"));
        QTRY_VERIFY(ui.window->findChild<QObject *>("exportDialog")->property("opened").toBool());
        click(ui.window, named(ui.root, "exportFormat_original"));
        click(ui.window, named(ui.root, "exportConfirmButton"));

        QTRY_COMPARE(ui.backend->errorMessage(), QString("Exported 2 of 3 photos. Download returned no data"));
        QCOMPARE(QDir(out).entryList(QDir::Files, QDir::Name), QStringList({"cloud-1.HEIC", "cloud-2.HEIC"}));
        QTest::qWait(4500); // a notice goes after 4 s
        auto *toast = named(ui.root, "noticeToast");
        QVERIFY(toast && toast->isVisible());
        QVERIFY(ui.snapshot("toast"));
        click(ui.window, named(ui.root, "toastDismissButton"));
        QTRY_VERIFY(!toast->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void hiddenSidebarLeavesButtonOnEveryPage_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        QTest::newRow("light-ar-rtl") << QString("ar") << true;
    }

    // Hiding the sidebar must leave a visible way back, clear of each page's own header.
    void hiddenSidebarLeavesButtonOnEveryPage() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        QVERIFY(ui.init("show-sidebar-" + QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        ui.window->resize(ui.window->minimumWidth(), 620);
        QTRY_COMPARE(ui.root->width(), qreal(ui.window->minimumWidth()));
        auto *sidebar = named(ui.root, "sidebar");
        auto *button = named(ui.root, "showSidebarButton");
        QVERIFY(sidebar && button);

        const auto check = [&](const char *neighbour) {
            QVERIFY(sidebar->isVisible());
            QVERIFY(!button->isVisible());
            pressChar(ui.window, 'S');
            QTRY_VERIFY(!sidebar->isVisible());
            settle(ui.window);
            QVERIFY(inViewport(button, ui.root));
            auto *item = named(ui.root, neighbour);
            QVERIFY2(item && item->isVisible(), neighbour);
            const QRectF buttonRect = button->mapRectToScene(button->boundingRect());
            const QRectF itemRect = item->mapRectToScene(item->boundingRect());
            const bool rtl = language == "ar";
            QCOMPARE(qRound(rtl ? ui.root->width() - buttonRect.right() : buttonRect.left()), 12);
            QVERIFY2(rtl ? itemRect.right() < buttonRect.left() : itemRect.left() > buttonRect.right(), neighbour);
            QVERIFY(ui.snapshot(neighbour));
            click(ui.window, button);
            QTRY_VERIFY(sidebar->isVisible());
            QVERIFY(!button->isVisible());
        };
        check("viewHeading");
        if (QTest::currentTestFailed())
            return;
        ui.backend->openViewer(0);
        QTRY_VERIFY(ui.backend->viewerOpen());
        check("viewerBackButton");
        if (QTest::currentTestFailed())
            return;
        ui.backend->closeViewer();
        ui.backend->openMap();
        QTRY_VERIFY(named(ui.root, "mapHeading"));
        check("mapHeading");
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #498: a control shows its tooltip under a resting pointer without setting hoverEnabled itself,
    // whatever the desktop's Qt theme says about hover. This platform's theme says no.
    void tooltipsDoNotNeedADesktopThemeWithHover() {
        UiHarness ui;
        QVERIFY(ui.init("tooltip-hover", "en", false, seedMultiYearCatalog));
        auto *button = named(ui.root, "showSidebarButton");
        QVERIFY(button);
        pressChar(ui.window, 'S');
        QTRY_VERIFY(button->isVisible());
        settle(ui.window);
        const auto tooltip = [&]() -> QObject * {
            QObject *tip = QQmlProperty(button, "ToolTip.toolTip", qmlContext(button)).read().value<QObject *>();
            return tip && tip->property("visible").toBool() ? tip : nullptr;
        };
        QVERIFY(!tooltip());
        QTest::mouseMove(ui.window, button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
        QTRY_VERIFY(button->property("hovered").toBool());
        QTRY_VERIFY(tooltip());
        QCOMPARE(tooltip()->property("text").toString(), QString("Show sidebar (S)"));
        // And it goes when the pointer leaves.
        QTest::mouseMove(ui.window, QPoint(ui.window->width() / 2, ui.window->height() / 2));
        QTRY_VERIFY(!tooltip() && !button->property("hovered").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void favoritesAndReflowScrubberCombinations() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("workflow-combos", "en", false, seedMultiYearCatalog));

        // Switch to Favorites (108 items: 1 per month) and jump to March 2019 via scrubber.
        click(ui.window, named(ui.root, "navFavorites"));
        QTRY_COMPARE(ui.backend->totalCount(), 108);
        auto *favMarch = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY2(favMarch != nullptr, "Scrubber missing March 2019 in Favorites view");
        click(ui.window, favMarch);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "Favorites March 2019 red");

        // Open viewer from Favorites, step forward to February 2019 favorite, close viewer.
        doubleClick(ui.window, ui.visibleTile("icloud|2019-03-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2019-03-0.png"));
        {
            QSignalSpy viewerRendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(viewerRendered.wait(2000));
        }
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2019-02-0.png"));
        QTest::qWait(50);
        click(ui.window, named(ui.root, "viewerBackButton"));
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // Return to All Photos, collapse sidebar (changes column count), jump to March 2019 again.
        click(ui.window, named(ui.root, "navAll"));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        pressChar(ui.window, 'S');
        QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
        {
            QSignalSpy reflowed(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(reflowed.wait(2000));
        }
        auto *allMarch = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(allMarch);
        click(ui.window, allMarch);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "All Photos March 2019 after sidebar collapse");
        pressChar(ui.window, 'S');
        QTRY_VERIFY(named(ui.root, "sidebar")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Adding to iCloud from the window (F3.7, Q29): a drop shows the hint, then the file as a
    // placeholder drawn from the file itself, with its badge and an Undo toast; Ctrl+Z, the
    // toast's Undo, a paste of image data and Ctrl+Shift+I all work from the keyboard. The
    // sidecar keeps the queue with chitra-sync's own SyncDatabase.
    void uploadDropPasteImportAndUndoInTheWindow() {
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("upload", "en", false, {}, script, true));
        QTRY_VERIFY(ui.backend->canUpload());
        QVERIFY(named(ui.root, "importButton")->isVisible());
        QImage red(64, 48, QImage::Format_RGB32);
        red.fill(QColor(220, 30, 30));
        const QString photo = ui.dir.filePath("red.png");
        QVERIFY(red.save(photo));

        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(photo)});
        const QPointF middle(ui.window->width() / 2.0, ui.window->height() / 2.0);
        QDragEnterEvent enter(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &enter);
        QDragMoveEvent move(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &move);
        QTRY_VERIFY(named(ui.root, "uploadDropHint")->isVisible());
        QVERIFY(ui.snapshot("drop-hint"));
        QDropEvent drop(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &drop);
        QTRY_VERIFY(!named(ui.root, "uploadDropHint")->isVisible());

        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(ui.backend->rowModel()->assetAt(0).value("sourceId").toString(), QString("upload"));
        auto *toast = named(ui.root, "uploadUndoToast");
        QTRY_VERIFY(toast->isVisible());
        QTRY_VERIFY(named(ui.root, "tileUploadBadge") && named(ui.root, "tileUploadBadge")->isVisible());
        QCOMPARE(named(ui.root, "tileUploadBadge")->height(), 16.0); // as the other badges
        // No tick to select it with: there is nothing to do with it yet.
        auto *uploadGrid = named(ui.root, "gridArea");
        const auto hoveredKey = [&] {
            auto *tile = uploadGrid->property("hoverTile").value<QQuickItem *>();
            return tile ? tile->property("compositeKey").toString() : QString();
        };
        settle(ui.window);
        QTest::mouseMove(ui.window, sceneRect(named(ui.root, "tileUploadBadge")).center().toPoint());
        QTRY_VERIFY(hoveredKey().startsWith("upload|"));
        QVERIFY(!named(ui.root, "tileSelectTick"));
        // The tile shows the dropped file's pixels.
        QQuickItem *thumb = nullptr;
        QTRY_VERIFY((thumb = findItem(ui.root, [](QQuickItem *i) {
            return i->objectName() == "tileThumbnail" && i->isVisible() && i->property("status").toInt() == 1;
        })));
        settle(ui.window);
        const QPoint centre = thumb->mapToScene(QPointF(thumb->width() / 2, thumb->height() / 2)).toPoint();
        const QImage frame = grabScene(ui.window);
        const QColor seen = frame.pixelColor(qRound(centre.x() * frame.devicePixelRatio()), qRound(centre.y() * frame.devicePixelRatio()));
        QVERIFY2(seen.red() > 180 && seen.green() < 80 && seen.blue() < 80, qPrintable(seen.name()));

        pressKey(ui.window, Qt::Key_Z, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QVERIFY(!toast->isVisible());
        QVERIFY(QFile::exists(photo));

        // Image data on the clipboard becomes a "Pasted image" file; the toast's Undo takes it
        // back and the file, which only existed to be uploaded, goes too.
        QByteArray png;
        QBuffer buffer(&png);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(red.save(&buffer, "PNG"));
        auto *clip = new QMimeData;
        clip->setData("image/png", png);
        QGuiApplication::clipboard()->setMimeData(clip);
        pressKey(ui.window, Qt::Key_V, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QVERIFY(ui.backend->rowModel()->assetAt(0).value("filename").toString().startsWith("Pasted image "));
        const QDir pasted(ui.dir.filePath("data/pasted"));
        QCOMPARE(pasted.entryList(QDir::Files).size(), 1);
        QTRY_VERIFY(toast->isVisible());
        click(ui.window, named(ui.root, "uploadUndoButton"));
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QTRY_COMPARE(pasted.entryList(QDir::Files).size(), 0);

        // Ctrl+Shift+I opens the picker; its files are added.
        ui.picker.nextFiles = {sourcePath("fixtures/cc0/001-matterhorn-sunset.jpg"),
                               sourcePath("fixtures/cc0/002-copenhagen-nyhavn.jpg"),
                               sourcePath("fixtures/cc0/004-emerald-alpine-lake.jpg")};
        pressKey(ui.window, Qt::Key_I, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        QTRY_VERIFY(toast->isVisible());
        QTRY_VERIFY(findItem(ui.root, [](QQuickItem *i) {
            return i->objectName() == "tileThumbnail" && i->isVisible() && i->property("status").toInt() == 1;
        }));
        settle(ui.window);
        QVERIFY(ui.snapshot("import-undo"));
        // A placeholder has nothing to copy yet: it says so instead of waiting on a download.
        pressKey(ui.window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY2(ui.backend->noticeMessage().contains("still uploading"), qPrintable(ui.backend->noticeMessage()));
        QVERIFY(!ui.backend->info()->property("open").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q29 album targets (#237): a drop on a sidebar album goes into it. A Shared Album that takes posts
    // asks, then the files upload and are posted to it (#670, Q74); one that takes none says why while
    // the drag is over it, and nothing is sent.
    void uploadDropOnASidebarAlbumAddsToItAndSharedAlbumsSayWhy() {
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("upload-album", "en", false, [](const QString &dataDir, const QString &) {
            {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open())
                    return false;
            }
            return execCatalog(dataDir,
                               "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
                               " ('icloud-shared', 'icloud_shared', 'Shared'), ('icloud_shared', 'icloud_shared', 'Shared');"
                               "INSERT INTO albums (source_id, album_id, zone_name, kind, title, can_post) VALUES"
                               " ('icloud', 'TRIP', 'PrimarySync', 'album', 'Trip', 0),"
                               " ('icloud-shared', 'SH1', '', 'shared', 'Family', 0),"
                               " ('icloud_shared', 'PARTY', '', 'shared', 'Party', 1);");
        }, script, true));
        QTRY_VERIFY(ui.backend->canUpload() && ui.backend->canAlbums() && ui.backend->canSharedAlbums());
        const QString photo = sourcePath("fixtures/cc0/001-matterhorn-sunset.jpg");
        const auto uploads = [&] {
            QList<QJsonObject> out;
            for (const QByteArray &line : fixtures::readFile(script.left(script.size() - 3) + ".commands").split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("cmd").toString() == "upload")
                    out << o;
            }
            return out;
        };
        const auto dropOn = [&](QQuickItem *row, const std::function<void()> &whileOver) {
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(photo)});
            QPointF at = row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
            QDragEnterEvent enter(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &enter);
            // Files over the window show the New Album row, which moves the rows below it.
            auto *newRow = named(ui.root, "newAlbumDropRow");
            QTRY_VERIFY(newRow && newRow->isVisible() && newRow->height() > 0);
            ui.window->grabWindow(); // lays the sidebar out
            at = row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
            QDragMoveEvent move(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &move);
            whileOver();
            QDropEvent drop(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &drop);
        };
        auto *label = named(ui.root, "uploadDropHintLabel");

        QQuickItem *trip = nullptr;
        QTRY_VERIFY((trip = named(ui.root, "userAlbum_0")) && trip->isVisible());
        dropOn(trip, [&] {
            QTRY_COMPARE(label->property("text").toString(), QString("Drop to add 1 item to “Trip”"));
            QVERIFY(trip->property("isDropTarget").toBool());
            QVERIFY(ui.snapshot("album-drop"));
        });
        QTRY_COMPARE(uploads().size(), 1);
        QCOMPARE(uploads().first().value("album_id").toString(), QString("TRIP"));
        QVERIFY(!trip->property("isDropTarget").toBool());

        const auto sharedRow = [&](const QString &albumId) -> QQuickItem * {
            for (int i = 0; i < 2; ++i) {
                QQuickItem *row = named(ui.root, QString("sharedAlbum_%1").arg(i));
                if (row && row->isVisible() && row->property("modelData").toMap().value("albumId").toString() == albumId)
                    return row;
            }
            return nullptr;
        };
        QQuickItem *family = nullptr;
        QTRY_VERIFY((family = sharedRow("SH1")));
        dropOn(family, [&] {
            QTRY_COMPARE(label->property("text").toString(), QString("This Shared Album doesn’t take photos from Chitra."));
            QVERIFY(!family->property("isDropTarget").toBool()); // files aren't taken there
        });
        QTRY_COMPARE(ui.backend->errorMessage(), QString("This Shared Album doesn’t take photos from Chitra."));
        QTest::qWait(50);
        QCOMPARE(uploads().size(), 1);

        // One that takes posts lights up, and asks before anything is sent: Escape sends nothing, Post
        // uploads the file to the library for the album.
        QQuickItem *party = sharedRow("PARTY");
        QVERIFY(party);
        auto *dialog = ui.window->findChild<QObject *>("uploadConfirmDialog");
        for (const bool post : {false, true}) {
            dropOn(party, [&] {
                QTRY_COMPARE(label->property("text").toString(), QString("Drop to post 1 item to “Party”"));
                QVERIFY(party->property("isDropTarget").toBool());
                if (post)
                    QVERIFY(ui.snapshot("shared-album-drop"));
            });
            QTRY_VERIFY2(dialog && dialog->property("opened").toBool(),
                         qPrintable(QString("post %1, asks “%2”, error “%3”").arg(post).arg(ui.backend->property("uploads").value<QObject *>()->property("confirmText").toString(),
                                                                                    ui.backend->errorMessage())));
            QCOMPARE(named(ui.root, "uploadConfirmText")->property("text").toString(), QString("Post 1 file to “Party”?"));
            QCOMPARE(dialog->property("title").toString(), QString("Post to Shared Album"));
            auto *button = named(ui.root, "uploadConfirmAddButton");
            QCOMPARE(button->property("text").toString(), QString("Post"));
            QTRY_VERIFY(button->hasActiveFocus());
            QCOMPARE(named(ui.root, "uploadConfirmDetail")->property("text").toString(),
                     QString("They’re also added to your iCloud Photos library."));
            for (const char *line : {"uploadConfirmAudience", "uploadConfirmLocation"})
                QVERIFY(named(ui.root, line)->isVisible());
            if (post)
                QVERIFY(ui.snapshot("shared-album-post"));
            // A held Return, from the step before say, posts nothing: only a fresh press does.
            for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Enter}) {
                QKeyEvent held(QEvent::KeyPress, key, Qt::NoModifier, "\r", true);
                QCoreApplication::sendEvent(ui.window, &held);
            }
            QTest::qWait(50);
            QVERIFY(dialog->property("opened").toBool());
            QCOMPARE(uploads().size(), 1);
            pressKey(ui.window, post ? Qt::Key_Return : Qt::Key_Escape);
            QTRY_VERIFY(!dialog->property("visible").toBool());
            if (post) {
                QTRY_COMPARE(uploads().size(), 2); // the sidecar logs it in its own time
            } else {
                QTest::qWait(50);
                QCOMPARE(uploads().size(), 1);
            }
        }
        QCOMPARE(uploads().last().value("post_album_id").toString(), QString("PARTY"));
        QVERIFY(!uploads().last().contains("album_id"));
        QTRY_VERIFY2(ui.backend->noticeMessage() == "Posted 1 photo to “Party”.", qPrintable(ui.backend->noticeMessage()));

        // While files are over the window a New Album row appears. A drop on it asks for the
        // album's name first (#237); what is typed names the album, Return adds. Its question is no post.
        auto *newRow = named(ui.root, "newAlbumDropRow");
        QVERIFY(newRow && !newRow->isVisible());
        {
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(photo)});
            const QPointF middle(ui.window->width() / 2.0, ui.window->height() / 2.0);
            QDragEnterEvent enter(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &enter);
            QTRY_VERIFY(newRow->isVisible() && newRow->height() > 0);
            const QPointF at = newRow->mapToScene(QPointF(newRow->width() / 2, newRow->height() / 2));
            QDragMoveEvent move(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &move);
            QTRY_COMPARE(label->property("text").toString(), QString("Drop to add 1 item to a new album"));
            QVERIFY(newRow->property("isDropTarget").toBool());
            QVERIFY(ui.snapshot("new-album-drop"));
            QDropEvent drop(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &drop);
        }
        QTRY_VERIFY(!newRow->isVisible());
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(named(ui.root, "uploadConfirmAddButton")->property("text").toString(), QString("Add"));
        QCOMPARE(dialog->property("title").toString(), QString("Add to iCloud"));
        QVERIFY(!named(ui.root, "uploadConfirmAudience")->isVisible());
        auto *name = named(ui.root, "uploadConfirmAlbumName");
        QVERIFY(name && name->isVisible());
        QTRY_VERIFY(name->hasActiveFocus());
        QCOMPARE(name->property("text").toString(), QString("New Album"));
        QVERIFY(ui.snapshot("new-album-name"));
        for (const char ch : QByteArray("Peaks")) // replaces the selected suggestion
            pressChar(ui.window, ch);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_COMPARE(uploads().size(), 3);
        // The upload command and the worker's refreshed album list arrive independently.
        const auto createdAlbum = [&]() {
            for (const QVariant &a : ui.backend->userAlbums())
                if (a.toMap().value("title").toString() == "Peaks")
                    return a.toMap().value("albumId").toString();
            return QString();
        };
        QString created;
        QTRY_VERIFY(!(created = createdAlbum()).isEmpty());
        QCOMPARE(uploads().last().value("album_id").toString(), created);
    }

    // A Shared Album's title comes from other people: however long it is, and however many line breaks it
    // holds, the hint under the drag and the question the drop asks stay inside the smallest window.
    void uploadDropOnALongSharedAlbumTitleStaysInTheWindow_data() {
        QTest::addColumn<QString>("title");
        QTest::newRow("long") << QString("Summer party with everyone ").repeated(20).trimmed();
        QTest::newRow("line breaks") << "Party" + QString(QChar(0x2028)).repeated(30) + QString(QChar(0x2029)).repeated(30)
                                            + "\n\n\tTime";
    }

    void uploadDropOnALongSharedAlbumTitleStaysInTheWindow() {
        QFETCH(QString, title);
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("upload-long-title", "en", false, [&](const QString &dataDir, const QString &) {
            {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open())
                    return false;
            }
            return execCatalog(dataDir,
                               "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
                               " ('icloud_shared', 'icloud_shared', 'Shared');"
                               "INSERT INTO albums (source_id, album_id, zone_name, kind, title, can_post) VALUES"
                               " ('icloud_shared', 'PARTY', '', 'shared', '" + title.toUtf8() + "', 1);");
        }, script, true));
        QTRY_VERIFY(ui.backend->canPostFiles() && ui.backend->sharedAlbums().size() == 1);
        ui.window->resize(720, 480);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        ui.backend->openAlbum("icloud_shared", "PARTY");
        QTRY_VERIFY(!ui.backend->viewLoading());
        settle(ui.window);
        const QRectF window(QPointF(0, 0), QSizeF(720, 480));

        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(sourcePath("fixtures/cc0/001-matterhorn-sunset.jpg"))});
        const QPointF at(ui.window->width() / 2.0, ui.window->height() / 2.0);
        QDragEnterEvent enter(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &enter);
        auto *label = named(ui.root, "uploadDropHintLabel");
        QTRY_VERIFY2(label->property("text").toString().startsWith("Drop to post 1 item to “"),
                     qPrintable(label->property("text").toString()));
        settle(ui.window);
        auto *pill = named(ui.root, "uploadDropHintPill");
        QVERIFY2(window.contains(sceneRect(pill)), qPrintable(QString("pill %1 wide").arg(pill->width())));
        const QString hint = label->property("text").toString();
        QVERIFY2(!hint.contains(QChar(0x2028)) && !hint.contains(QChar(0x2029)) && !hint.contains('\n'), qPrintable(hint));
        QCOMPARE(label->property("truncated").toBool(), title.size() > 100); // the title on one line, cut only when long
        QCOMPARE(label->property("lineCount").toInt(), 1);
        QVERIFY(label->property("contentWidth").toReal() <= label->width() + 0.5);
        QVERIFY(label->property("contentHeight").toReal() <= pill->height());
        QVERIFY(sceneRect(pill).contains(sceneRect(label)));
        QVERIFY(ui.snapshot(QString("hint-%1").arg(QTest::currentDataTag()).replace(' ', '-')));

        QDropEvent drop(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &drop);
        auto *dialog = ui.window->findChild<QObject *>("uploadConfirmDialog");
        QTRY_VERIFY2(dialog && dialog->property("opened").toBool(), qPrintable(ui.backend->errorMessage()));
        auto *button = named(ui.root, "uploadConfirmAddButton");
        QTRY_VERIFY(button->hasActiveFocus());
        settle(ui.window);
        QCOMPARE(button->property("text").toString(), QString("Post"));
        for (const char *name : {"uploadConfirmAddButton", "uploadConfirmCancelButton"})
            QVERIFY2(window.contains(sceneRect(named(ui.root, name))),
                     qPrintable(QString("%1 at %2").arg(name).arg(sceneRect(named(ui.root, name)).bottom())));
        QVERIFY(ui.snapshot(QString("question-%1").arg(QTest::currentDataTag()).replace(' ', '-')));
        pressKey(ui.window, Qt::Key_Escape); // nothing is sent
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The sidebar's list can arrive after its album is open, and can swap one album for another
    // without changing length. The hint of a drag already over the window follows it.
    void uploadDropHintFollowsTheSharedAlbumList_data() {
        QTest::addColumn<bool>("replaces");
        QTest::newRow("arrives") << false;
        QTest::newRow("replaces") << true;
    }

    void uploadDropHintFollowsTheSharedAlbumList() {
        QFETCH(bool, replaces);
        UiHarness ui;
        const QString script = fakeSidecar(ui.dir.path(), R"PY(
resumes = 0
def resume(msg):
    global resumes
    resumes += 1
    if resumes == 1:
        auth(apple_id='')
        emit('capabilities', canUpload=True, canAlbums=True)
    else:
        emit('albums_updated')
serve(auth_resume=resume)
)PY");
        QVERIFY(!script.isEmpty());
        QVERIFY(ui.init("upload-hint-list", "en", false, [&](const QString &dataDir, const QString &) {
            {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open())
                    return false;
            }
            return execCatalog(dataDir,
                               "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
                               " ('icloud-shared', 'icloud_shared', 'Shared');")
                && (!replaces || execCatalog(dataDir, "INSERT INTO albums (source_id, album_id, zone_name, kind, title) "
                                                      "VALUES ('icloud-shared', 'SH0', '', 'shared', 'Old');"));
        }, script, true));
        QTRY_VERIFY(ui.backend->canUpload() && ui.backend->canAlbums());
        QTRY_COMPARE(ui.backend->sharedAlbums().size(), replaces ? 1 : 0);
        ui.backend->openAlbum("icloud-shared", "SH1");
        QTRY_VERIFY(!ui.backend->viewLoading());

        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(sourcePath("fixtures/cc0/001-matterhorn-sunset.jpg"))});
        const QPointF at(ui.window->width() / 2.0, ui.window->height() / 2.0);
        QDragEnterEvent enter(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &enter);
        auto *label = named(ui.root, "uploadDropHintLabel");
        QTRY_COMPARE(label->property("text").toString(), QString("Drop to add 1 item to “SH1”"));

        QVERIFY(execCatalog(ui.dir.filePath("data"),
                            "DELETE FROM albums WHERE album_id = 'SH0';"
                            "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES"
                            " ('icloud-shared', 'SH1', '', 'shared', 'Family');"));
        ui.backend->retryAuth();
        QTRY_VERIFY(ui.backend->sharedAlbums().size() == 1
                    && ui.backend->sharedAlbums().first().toMap().value("albumId").toString() == "SH1");
        // One that takes no posts (#670).
        QTRY_COMPARE(label->property("text").toString(), QString("This Shared Album doesn’t take photos from Chitra."));

        QDropEvent drop(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &drop);
        QTRY_COMPARE(ui.backend->errorMessage(), QString("This Shared Album doesn’t take photos from Chitra."));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #436: the sheet an album proposal opens. Its photos are the proposed ones, drawn; keys and
    // mouse answer it; the grid gets the focus back.
    void albumProposalSheet_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QSize>("size");
        QTest::newRow("dark-en") << "en" << false << QSize(1280, 800);
        QTest::newRow("light-ar-minimum") << "ar" << true << QSize(720, 480);
        QTest::newRow("dark-ru-minimum") << "ru" << false << QSize(720, 480);
    }
    void albumProposalSheet() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, size);
        QStringList outcomes; // outlives ui, whose backend answers an open proposal as it goes
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        // 40 photos, each its own colour.
        const auto colorOf = [](int i) { return QColor::fromHsv(i * 9, 200, 220); };
        QVERIFY(ui.init("album-proposal-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            QVector<chitra::LightAsset> photos;
            for (int i = 0; i < 40; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QStringLiteral("p%1").arg(i);
                a.filename = a.assetId + ".HEIC";
                a.thumbChecksum = "proposal-" + a.assetId;
                a.localDay = 20261115;
                a.captureEpochMs = 1794744000000LL - i * 1000;
                a.width = 96;
                a.height = 72;
                QImage image(96, 72, QImage::Format_RGB32);
                image.fill(colorOf(i));
                QByteArray png;
                QBuffer buffer(&png);
                if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")
                    || cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png).isEmpty())
                    return false;
                photos.push_back(a);
            }
            return fixtures::seedAssets(db, "icloud", photos);
        }, script, true));
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        QTRY_VERIFY(ui.backend->canAlbums());
        QTRY_COMPARE(ui.backend->totalCount(), 40);
        const auto commands = [&] {
            QStringList out;
            for (const QByteArray &line : fixtures::readFile(ui.dir.filePath("upload.commands")).split('\n'))
                if (const QJsonObject o = QJsonDocument::fromJson(line).object(); !o.isEmpty())
                    out << o.value("cmd").toString();
            return out;
        };
        const auto propose = [&](const QString &title, const QStringList &ids) {
            ui.backend->albumProposal()->propose(title, ids, {}, [&](const QString &json) {
                outcomes << QJsonDocument::fromJson(json.toUtf8()).object().value("outcome").toString();
            });
        };
        auto *dialog = ui.window->findChild<QObject *>("albumProposalDialog");
        auto *loader = dialog ? qvariant_cast<QQuickItem *>(dialog->property("contentItem")) : nullptr;
        QVERIFY(loader && !loader->property("active").toBool()); // costs nothing until asked
        ui.root->forceActiveFocus();
        QTRY_VERIFY(ui.visibleTile("icloud|p0"));
        click(ui.window, ui.visibleTile("icloud|p0"));
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        const int focused = ui.backend->focusedIndex();

        // A long title and one photo that can't be added, so every line shows.
        QStringList ids{"nope"};
        for (int i = 39; i >= 0; --i)
            ids << QStringLiteral("p%1").arg(i);
        const QString title = QStringLiteral("<b>Peaks</b> ") + QString("long title ").repeated(22).trimmed();
        QVERIFY(title.size() > 200 && title.size() <= chitra::AlbumProposal::kMaxTitleLength);
        propose(title, ids);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *photos = named(ui.root, "albumProposalPhotos");
        QVERIFY(photos && photos->hasActiveFocus()); // not a button: typing can't answer it
        QCOMPARE(photos->property("count").toInt(), 40);
        auto *titleLabel = named(ui.root, "albumProposalTitle");
        QCOMPARE(titleLabel->property("text").toString(), title);
        QCOMPARE(titleLabel->property("textFormat").toInt(), int(Qt::PlainText));
        QTRY_VERIFY(!titleLabel->property("truncated").toBool()); // once laid out
        QVERIFY(named(ui.root, "albumProposalLeftOut")->isVisible());
        QVERIFY(!named(ui.root, "albumProposalBlocked")->isVisible());
        settle(ui.window);

        // Everything is inside the dialog, and the dialog inside the window.
        const QRectF frame = sceneRect(qvariant_cast<QQuickItem *>(dialog->property("background")));
        QVERIFY(QRectF(QPointF(), QSizeF(size)).contains(frame));
        QRectF above;
        for (const char *name : {"albumProposalTitle", "albumProposalText", "albumProposalPhotos", "albumProposalLeftOut",
                                 "albumProposalCreateButton"}) {
            const QRectF rect = sceneRect(named(ui.root, name));
            QVERIFY2(frame.contains(rect) && rect.height() > 10, name);
            QVERIFY2(above.isNull() || rect.top() >= above.bottom() - 0.5, name);
            above = rect;
        }
        auto *cancelButton = named(ui.root, "albumProposalCancelButton");
        auto *createButton = named(ui.root, "albumProposalCreateButton");
        QVERIFY(frame.contains(sceneRect(cancelButton)));
        QCOMPARE(sceneRect(cancelButton).center().x() > sceneRect(createButton).center().x(), language == "ar");

        // The first tiles show the first proposed photos: by identity and by pixels.
        for (int i = 0; i < 4; ++i) {
            auto *tile = named(ui.root, QStringLiteral("albumProposalPhoto_%1").arg(i));
            QVERIFY(tile);
            QCOMPARE(mapProperty(tile, "modelData").value("key").toString(), QStringLiteral("icloud|p%1").arg(39 - i));
            auto *thumb = named(tile, "albumProposalThumbnail");
            QTRY_COMPARE(thumb->property("status").toInt(), 1);
            const auto drawn = [&] {
                const QImage shot = ui.window->grabWindow();
                const QPointF at = tile->mapToScene(QPointF(tile->width() / 2, 12));
                const QColor pixel = shot.pixelColor((at * shot.devicePixelRatio()).toPoint()), want = colorOf(39 - i);
                return qAbs(pixel.red() - want.red()) < 6 && qAbs(pixel.green() - want.green()) < 6
                    && qAbs(pixel.blue() - want.blue()) < 6;
            };
            QTRY_VERIFY(drawn());
        }
        const QPointF first = named(ui.root, "albumProposalPhoto_0")->mapToScene(QPointF());
        QCOMPARE(named(ui.root, "albumProposalPhoto_1")->mapToScene(QPointF()).x() < first.x(), language == "ar");
        QVERIFY(ui.snapshot("open"));

        // Return, and the grid's own keys, do nothing here. Arrows and the wheel look through the photos.
        pressKey(ui.window, Qt::Key_Return);
        pressChar(ui.window, 'F');
        pressKey(ui.window, Qt::Key_Down);
        QVERIFY(photos->property("currentIndex").toInt() > 0);
        QVERIFY(dialog->property("opened").toBool() && !ui.backend->viewerOpen());
        const QPointF middle = photos->mapToScene(QPointF(photos->width() / 2, photos->height() / 2));
        QWheelEvent wheel(middle, middle, QPoint(), QPoint(0, -120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(ui.window, &wheel);
        QTRY_VERIFY(photos->property("contentY").toReal() > 0);

        // Escape: cancelled, nothing sent, the grid as it was.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(outcomes, QStringList{"cancelled"});
        QTRY_VERIFY(!loader->property("active").toBool());
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        QCOMPARE(ui.backend->focusedIndex(), focused);

        // Cancel by mouse.
        propose("Peaks", {"p1"});
        QTRY_VERIFY(dialog->property("opened").toBool());
        click(ui.window, named(ui.root, "albumProposalCancelButton"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(outcomes, (QStringList{"cancelled", "cancelled"}));
        QVERIFY(commands().isEmpty());

        // Tab, Tab, Return: created, with its photos in the sidebar, and no view change.
        propose("Peaks", {"p1", "p2"});
        QTRY_VERIFY(dialog->property("opened").toBool());
        QVERIFY(ui.snapshot("short"));
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(named(ui.root, "albumProposalCancelButton")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(named(ui.root, "albumProposalCreateButton")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_COMPARE(outcomes.size(), 3);
        QCOMPARE(outcomes.last(), QString("created"));
        QCOMPARE(commands(), (QStringList{"album_create", "album_add"}));
        QTRY_COMPARE(ui.backend->userAlbums().size(), 1);
        QTRY_COMPARE(ui.backend->userAlbums().first().toMap().value("itemCount").toInt(), 2);
        QTRY_VERIFY(named(ui.root, "userAlbum_0") && named(ui.root, "userAlbum_0")->isVisible());
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());

        // The libraries close while it asks: Create turns off until they are back, and the sheet
        // says why. When they can't be opened it goes away, and gives the keys back.
        propose("Peaks", {"p1"});
        QTRY_VERIFY(dialog->property("opened").toBool());
        QVERIFY(named(ui.root, "albumProposalCreateButton")->isEnabled());
        const auto setMode = [&](const QByteArray &mode) {
            QFile file(ui.dir.filePath("upload.mode"));
            return file.open(QIODevice::WriteOnly) && file.write(mode) == mode.size();
        };
        QVERIFY(setMode("libraries_closed"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!ui.backend->canAlbums());
        QTRY_VERIFY(!named(ui.root, "albumProposalCreateButton")->isEnabled());
        QVERIFY(named(ui.root, "albumProposalBlocked")->isVisible());
        QVERIFY(ui.snapshot("blocked"));
        QVERIFY(setMode("libraries_fail"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(outcomes.last(), QString("unavailable"));
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        QCOMPARE(commands().size(), 2);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The upload sidecar, which allows albums and logs every write, for ui.init().
    static QString albumSidecar(const UiHarness &ui) {
        const QString script = ui.dir.filePath("upload.py");
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        return QFile::copy(sourcePath("tests/upload_sidecar.py"), script)
                && QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner)
            ? script : QString();
    }
    // A window with 12 photos (sel-000…, each its own colour) and, unless `albums` is off, the albums
    // Trip and Tripod, Inner in the folder Travels, and the Shared Album Trip with family, which takes
    // no posts. postable() adds five that do.
    static QByteArray postable() {
        return "INSERT INTO albums (source_id, album_id, zone_name, kind, title, can_post) VALUES"
               " ('icloud_shared', 'GAMES', '', 'shared', 'Games', 1), ('icloud_shared', 'PARTY', '', 'shared', 'Trip party', 1),"
               " ('icloud_shared', 'W1', '', 'shared', 'Week 1', 1), ('icloud_shared', 'W2', '', 'shared', 'Week 2', 1),"
               " ('icloud_shared', 'W3', '', 'shared', 'Week 3', 1);";
    }
    static void openWithAlbums(UiHarness &ui, const QString &name, const QString &language = "en", bool albums = true,
                               const QSize &size = {1280, 800}, bool light = false, int photos = 12,
                               const QByteArray &extraSql = {}) {
        QVERIFY(ui.init(name, language, light, [albums, photos, extraSql](const QString &dataDir, const QString &rootDir) {
            return seedSelectable(dataDir, rootDir, photos)
                && (!albums || execCatalog(dataDir,
                    "INSERT INTO sources (source_id, kind, label) VALUES ('icloud_shared', 'icloud_shared', 'Shared');"
                    "INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id, position) VALUES"
                    " ('icloud', 'TRIP', 'PrimarySync', 'album', 'Trip', '', 0),"
                    " ('icloud', 'TRIPOD', 'PrimarySync', 'album', 'Tripod', '', 1),"
                    " ('icloud', 'FOLD', 'PrimarySync', 'folder', 'Travels', '', 2),"
                    " ('icloud', 'INNER', 'PrimarySync', 'album', 'Inner', 'FOLD', 0),"
                    " ('icloud_shared', 'SH1', '', 'shared', 'Trip with family', '', 0);"))
                && (extraSql.isEmpty() || execCatalog(dataDir, extraSql));
        }, albumSidecar(ui), true));
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        QTRY_VERIFY(ui.backend->canAlbums());
        QTRY_COMPARE(ui.backend->totalCount(), photos);
        QTRY_COMPARE(ui.backend->userAlbums().size(), albums ? 4 : 0);
        ui.backend->setAlbumSortOrder("name_asc");
        QTRY_VERIFY(ui.visibleTile("icloud|sel-005"));
        settle(ui.window);
    }
    // Each write the sidecar was sent: the command, what it names, and its photos.
    static QStringList albumWrites(const UiHarness &ui) {
        QStringList out;
        for (const QByteArray &line : fixtures::readFile(ui.dir.filePath("upload.commands")).split('\n'))
            if (const QJsonObject o = QJsonDocument::fromJson(line).object(); o.value("cmd").toString() == "album_rename")
                out << QStringLiteral("album_rename %1 %2").arg(o.value("album_id").toString(), o.value("title").toString());
            else if (!o.isEmpty())
                out << QStringLiteral("%1 %2 %3").arg(o.value("cmd").toString(),
                                                     o.value("title").toString() + o.value("album_id").toString(),
                                                     o.value("asset_ids").toVariant().toStringList().join(',')).trimmed();
        return out;
    }
    static QObject *pickerDialog(const UiHarness &ui) { return ui.window->findChild<QObject *>("albumPickerDialog"); }
    static bool pickerOpens(const UiHarness &ui, const char *focused = "albumPickerFilter") {
        const bool open = QTest::qWaitFor([&] {
            auto *field = named(ui.root, focused);
            return pickerDialog(ui)->property("opened").toBool() && field && field->hasActiveFocus();
        });
        settle(ui.window); // its rows are laid out
        return open;
    }
    static bool pickerClosed(const UiHarness &ui) {
        return QTest::qWaitFor([&] {
            auto *loader = qvariant_cast<QQuickItem *>(pickerDialog(ui)->property("contentItem"));
            return !pickerDialog(ui)->property("visible").toBool() && !loader->property("active").toBool();
        });
    }
    // A double click as a hand makes it: what the first click brings up is drawn before the second.
    static void doubleClickSlowly(const UiHarness &ui, const QPoint &at) {
        QTest::mouseMove(ui.window, at);
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        settle(ui.window);
        QTest::lastMouseTimestamp -= QTest::mouseDoubleClickInterval; // mouseClick adds it to keep clicks apart
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        settle(ui.window);
    }
    static QStringList pickerRows(const UiHarness &ui) {
        QStringList titles;
        const int count = named(ui.root, "albumPickerList")->property("count").toInt();
        settle(ui.window);
        for (int i = 0; i < count; ++i)
            if (auto *row = named(ui.root, QStringLiteral("albumPickerRow_%1").arg(i)))
                titles << mapProperty(row->parentItem(), "modelData").value("title").toString();
        return titles;
    }
    static QString tileName(int i) { return QStringLiteral("icloud|sel-%1").arg(i, 3, 10, QLatin1Char('0')); }

    static QPoint centreOf(const QQuickItem *item) {
        return item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
    }
    // Presses a tile and carries it to a point, the button still held.
    static void dragTile(const UiHarness &ui, int photo, const QPoint &to) {
        auto *tile = ui.visibleTile(tileName(photo));
        QVERIFY(tile);
        const QPoint from = centreOf(tile);
        pressAndDrag(ui.window, tile, to - from);
    }
    static void release(const UiHarness &ui, const QPoint &at) {
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, at);
    }
    static QString dropHint(const UiHarness &ui) {
        return named(ui.root, "uploadDropHint")->isVisible()
            ? named(ui.root, "uploadDropHintLabel")->property("text").toString() : QString();
    }
    static QByteArray fetches(const UiHarness &ui) { return fixtures::readFile(ui.dir.filePath("upload.fetches")); }

    // #574, while the files are still downloading: the drag is the window's own, and a release
    // over an album adds the photos without waiting for any of them.
    void draggedPhotosGoIntoASidebarAlbumBeforeTheirFilesArrive() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        openWithAlbums(ui, "album-drag");
        if (QTest::currentTestFailed())
            return;
        QVERIFY(QDir(ui.dir.filePath("cache/originals")).removeRecursively());
        int launches = 0;
        ui.backend->setDragLauncher([&](const QList<QUrl> &, const QImage &) { ++launches; });
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE assets SET zone_name = 'SharedSync-AB' WHERE asset_id = 'sel-002';"
                                                     "UPDATE assets SET zone_name = 'Elsewhere' WHERE asset_id = 'sel-007';"));
        for (int i : {4, 2})
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);

        // A selected photo takes the selection, Shared Library photos included.
        QPoint at = centreOf(albumRow(ui, "TRIP"));
        dragTile(ui, 2, at);
        QVERIFY(ui.backend->dragOutPreparing());
        QTRY_COMPARE(dropHint(ui), QString("Drop to add 2 items to “Trip”"));
        QVERIFY(named(ui.root, "dragOutGhost")->isVisible());
        QVERIFY(albumRow(ui, "TRIP")->property("isDropTarget").toBool());
        QVERIFY(!named(ui.root, "newAlbumDropRow")->isVisible());
        QTRY_VERIFY(fetches(ui).contains("sel-004"));
        QVERIFY(ui.snapshot("held"));
        release(ui, at);
        QTRY_COMPARE(albumWrites(ui), QStringList{"album_add TRIP sel-002,sel-004"});
        QTRY_COMPARE(ui.backend->noticeMessage(), QString("Added 2 photos to “Trip”."));
        QVERIFY(ui.backend->errorMessage().isEmpty());
        QVERIFY(!ui.backend->dragOutPreparing());
        QVERIFY(!albumRow(ui, "TRIP")->property("isDropTarget").toBool());
        QCOMPARE(dropHint(ui), QString());
        QTRY_VERIFY(fetches(ui).contains("cancel_fetches")); // nobody else wants them

        // An unselected photo goes alone.
        at = centreOf(albumRow(ui, "TRIPOD"));
        dragTile(ui, 5, at);
        QTRY_COMPARE(dropHint(ui), QString("Drop to add 1 item to “Trip""od”"));
        release(ui, at);
        QStringList want{"album_add TRIP sel-002,sel-004", "album_add TRIPOD sel-005"};
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_VERIFY(ui.backend->albumPicker()->idle());
        QCOMPARE(ui.backend->selectedCount(), 2);

        // Elsewhere in the window: nothing to see, nothing written; the files still matter.
        const QPoint grid = centreOf(ui.visibleTile(tileName(9)));
        dragTile(ui, 5, grid);
        QVERIFY(ui.backend->dragOutPreparing());
        QCOMPARE(dropHint(ui), QString());
        QVERIFY(!named(ui.root, "newAlbumDropRow")->isVisible());
        release(ui, grid);
        QVERIFY(ui.backend->noticeMessage().contains("Still downloading"));

        // Photos that can't be in an album are left out, and said.
        for (int i : {7})
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);
        at = centreOf(albumRow(ui, "TRIPOD"));
        dragTile(ui, 7, at);
        release(ui, at);
        want << "album_add TRIPOD sel-002,sel-004";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_COMPARE(ui.backend->noticeMessage(), QString("Added to “Trip""od”; 1 photo was left out."));

        // A closed folder opens under the pointer; its albums take the drop.
        ui.backend->toggleAlbumFolder("FOLD");
        QTRY_COMPARE(ui.backend->userAlbums().size(), 3);
        settle(ui.window);
        at = centreOf(albumRow(ui, "FOLD"));
        dragTile(ui, 5, at);
        QCOMPARE(dropHint(ui), QString("Folders hold albums, not photos. Drop on an album inside it."));
        QTRY_COMPARE(ui.backend->userAlbums().size(), 4);
        settle(ui.window);
        at = centreOf(albumRow(ui, "INNER"));
        QTest::mouseMove(ui.window, at);
        QTRY_COMPARE(dropHint(ui), QString("Drop to add 1 item to “Inner”"));
        release(ui, at);
        want << "album_add INNER sel-005";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_VERIFY(ui.backend->albumPicker()->idle());

        // Folders and Shared Albums that take no posts say why, also after the release.
        for (const auto &[row, why] : {std::pair{albumRow(ui, "FOLD"), "Folders hold albums"},
                                       std::pair{named(ui.root, "sharedAlbum_0"), "This Shared Album doesn’t"}}) {
            QVERIFY(row && row->isVisible());
            at = centreOf(row);
            dragTile(ui, 5, at);
            QVERIFY2(dropHint(ui).startsWith(why), qPrintable(dropHint(ui)));
            release(ui, at);
            QVERIFY2(ui.backend->errorMessage().startsWith(why), qPrintable(ui.backend->errorMessage()));
        }

        // The album that is open has them already.
        ui.backend->openAlbum("icloud", "TRIP");
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QTRY_VERIFY(ui.visibleTile(tileName(2)));
        settle(ui.window);
        at = centreOf(albumRow(ui, "TRIP"));
        dragTile(ui, 2, at);
        QCOMPARE(dropHint(ui), QString("Already in “Trip”."));
        release(ui, at);
        QCOMPARE(ui.backend->errorMessage(), QString("Already in “Trip”."));
        ui.backend->setView("all");
        QTRY_VERIFY(ui.visibleTile(tileName(5)));

        // Albums turned off: it says so, and sends nothing.
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "libraries_closed"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!ui.backend->canAlbums());
        settle(ui.window);
        at = centreOf(albumRow(ui, "TRIP"));
        dragTile(ui, 5, at);
        QCOMPARE(dropHint(ui), QString("Can’t add to albums right now"));
        release(ui, at);
        QCOMPARE(ui.backend->errorMessage(), QString("Can’t add to albums right now"));
        QTest::qWait(100);
        QCOMPARE(albumWrites(ui), want);
        QCOMPARE(launches, 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #574 and #573's limits: too many to download for other apps still go into an album, and
    // more than 500 are refused in the sheet's words.
    void draggedSelectionsTooLargeForFiles_data() {
        QTest::addColumn<int>("photos");
        QTest::newRow("too many downloads") << 60;
        QTest::newRow("over the album limit") << 501;
    }
    void draggedSelectionsTooLargeForFiles() {
        QFETCH(int, photos);
        UiHarness ui;
        openWithAlbums(ui, "album-drag-large", "en", true, {1280, 800}, false, photos);
        if (QTest::currentTestFailed())
            return;
        QVERIFY(QDir(ui.dir.filePath("cache/originals")).removeRecursively());
        ui.backend->selectAll();
        QCOMPARE(ui.backend->selectedCount(), photos);
        const QString tooMany = "Too many of these photos still need downloading";
        const auto failed = [&] { return ui.backend->property("dragOutFailed").toBool(); };

        const QPoint grid = centreOf(ui.visibleTile(tileName(9)));
        dragTile(ui, 2, grid);
        QTRY_VERIFY(failed());
        QVERIFY(ui.backend->noticeMessage().isEmpty()); // held while the button is
        release(ui, grid);
        QVERIFY2(ui.backend->noticeMessage().startsWith(tooMany), qPrintable(ui.backend->noticeMessage()));
        ui.backend->clearNotice();

        const QPoint at = centreOf(albumRow(ui, "TRIP"));
        dragTile(ui, 2, at);
        QTRY_VERIFY(failed());
        release(ui, at);
        if (photos > 500) {
            const QString limit = "Select up to 500 photos at a time";
            QCOMPARE(ui.backend->errorMessage(), limit);
            QTest::qWait(100);
            QVERIFY(albumWrites(ui).isEmpty());
        } else {
            QTRY_COMPARE(albumWrites(ui).size(), 1);
            QStringList ids;
            for (int i = 0; i < photos; ++i)
                ids << QStringLiteral("sel-%1").arg(i, 3, 10, QLatin1Char('0'));
            QCOMPARE(albumWrites(ui).first(), "album_add TRIP " + ids.join(','));
            QTRY_COMPARE(ui.backend->noticeMessage(), QString("Added 60 photos to “Trip”."));
        }
        QVERIFY(!ui.backend->noticeMessage().startsWith(tooMany));
    }

    // Opens the viewer on a photo and carries it to a point, the button still held.
    static void dragViewer(const UiHarness &ui, int photo, const QPoint &to) {
        ui.backend->openViewer(photo);
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *image = named(ui.root, "viewerImage");
        QVERIFY(image);
        settle(ui.window);
        const QPoint from = centreOf(image);
        pressAndDrag(ui.window, image, to - from);
    }

    // #574: the drag ends over an album without the button being let go there, so nothing is
    // added. Qt ends the drag first and says that it was canceled only then, or never.
    void canceledDragOverAnAlbumAddsNothing_data() {
        QTest::addColumn<QString>("how");
        QTest::addColumn<bool>("viewer");
        for (const char *how : {"another item grabs", "window deactivated", "Escape"}) {
            QTest::addRow("%s, grid", how) << QString(how) << false;
            QTest::addRow("%s, viewer", how) << QString(how) << true;
        }
    }
    void canceledDragOverAnAlbumAddsNothing() {
        QFETCH(QString, how);
        QFETCH(bool, viewer);
        UiHarness ui;
        openWithAlbums(ui, "album-drag-canceled");
        if (QTest::currentTestFailed())
            return;
        QVERIFY(QDir(ui.dir.filePath("cache/originals")).removeRecursively());
        ui.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) {});
        for (int i : {4, 2}) // not what the viewer drags
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);
        struct Thief : QObject {
            QQuickItem *item = nullptr;
            bool eventFilter(QObject *, QEvent *event) override {
                if (event->type() == QEvent::MouseMove && item) {
                    auto *move = static_cast<QMouseEvent *>(event);
                    move->setExclusiveGrabber(move->point(0), std::exchange(item, nullptr));
                }
                return false;
            }
        } thief;
        const auto drag = [&](const QPoint &to) { viewer ? dragViewer(ui, 5, to) : dragTile(ui, 5, to); };
        const QPoint at = centreOf(albumRow(ui, "TRIP"));
        drag(at);
        QTRY_COMPARE(dropHint(ui), QString("Drop to add 1 item to “Trip”"));
        if (how == "Escape") {
            pressKey(ui.window, Qt::Key_Escape);
        } else if (how == "window deactivated") {
            QEvent deactivate(QEvent::WindowDeactivate);
            QCoreApplication::sendEvent(ui.window, &deactivate);
        } else {
            ui.window->installEventFilter(&thief);
            thief.item = ui.root;
            QTest::mouseMove(ui.window, at + QPoint(1, 0));
            QVERIFY(!thief.item);
        }
        QTRY_VERIFY(!ui.backend->dragOutPreparing());
        QCOMPARE(dropHint(ui), QString());
        QVERIFY(!albumRow(ui, "TRIP")->property("isDropTarget").toBool());
        release(ui, at);
        settle(ui.window);
        QTest::qWait(100);
        QVERIFY(ui.backend->albumPicker()->idle());
        QVERIFY(albumWrites(ui).isEmpty());
        QCOMPARE(ui.backend->viewerOpen(), viewer); // Escape ended the drag alone
        QCOMPARE(ui.backend->selectedCount(), 2);

        // Elsewhere, it says that the files are still coming.
        ui.backend->clearNotice();
        const QPoint elsewhere(900, 600);
        drag(elsewhere);
        QVERIFY(ui.backend->dragOutPreparing());
        QTRY_VERIFY(QGuiApplication::overrideCursor()); // the files were looked up, and are on their way
        release(ui, elsewhere);
        QVERIFY(!ui.backend->dragOutPreparing());
        QVERIFY(ui.backend->noticeMessage().contains("Still downloading"));

        // The next drag is as good as any, and takes the one photo.
        drag(at);
        QTRY_COMPARE(dropHint(ui), QString("Drop to add 1 item to “Trip”"));
        release(ui, at);
        QTRY_COMPARE(albumWrites(ui), QStringList{"album_add TRIP sel-005"});
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #574: what takes the photos is the row under the pointer when the button is let go, also
    // when the list moved under a still pointer, and after a drag of a single move.
    void releaseIsReadWhereTheButtonIsLetGo() {
        UiHarness ui;
        openWithAlbums(ui, "album-drag-release-point", "en", true, {1280, 420});
        if (QTest::currentTestFailed())
            return;
        QVERIFY(QDir(ui.dir.filePath("cache/originals")).removeRecursively());
        ui.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) {});

        // A folder that opened under the pointer still says why it takes nothing.
        ui.backend->toggleAlbumFolder("FOLD");
        QTRY_COMPARE(ui.backend->userAlbums().size(), 3);
        settle(ui.window);
        QPoint at = centreOf(albumRow(ui, "FOLD"));
        dragTile(ui, 5, at);
        QTRY_COMPARE(ui.backend->userAlbums().size(), 4);
        settle(ui.window);
        release(ui, at);
        QVERIFY2(ui.backend->errorMessage().startsWith("Folders hold albums"), qPrintable(ui.backend->errorMessage()));
        ui.backend->clearNotice();

        // The list scrolls under the pointer: the album now under it takes them.
        auto *scroll = named(ui.root, "sidebarScroll");
        QVERIFY(scroll);
        at = centreOf(albumRow(ui, "TRIP"));
        const int by = centreOf(albumRow(ui, "TRIPOD")).y() - at.y();
        const qreal end = scroll->property("contentHeight").toReal() - scroll->height();
        QVERIFY2(by > 0 && scroll->property("contentY").toReal() + by <= end, qPrintable(QStringLiteral("%1 of %2").arg(by).arg(end)));
        dragTile(ui, 5, at);
        QTRY_COMPARE(dropHint(ui), QString("Drop to add 1 item to “Trip”"));
        scroll->setProperty("contentY", scroll->property("contentY").toReal() + by);
        settle(ui.window);
        QCOMPARE(centreOf(albumRow(ui, "TRIPOD")), at);
        release(ui, at);
        QStringList want{"album_add TRIPOD sel-005"};
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_VERIFY(ui.backend->albumPicker()->idle());
        scroll->setProperty("contentY", 0);
        settle(ui.window);

        // One move from the photo to the album, then the release.
        at = centreOf(albumRow(ui, "TRIP"));
        const QPoint from = centreOf(ui.visibleTile(tileName(4)));
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, from);
        QTest::mouseMove(ui.window, at);
        QVERIFY(ui.backend->dragOutPreparing());
        release(ui, at);
        want << "album_add TRIP sel-004";
        QTRY_COMPARE(albumWrites(ui), want);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #574: a row scrolled out of the sidebar's view is under its header, and takes nothing there.
    void albumsScrolledOutOfSightTakeNoDrop() {
        UiHarness ui;
        openWithAlbums(ui, "album-drag-scrolled");
        if (QTest::currentTestFailed())
            return;
        QVERIFY(QDir(ui.dir.filePath("cache/originals")).removeRecursively());
        ui.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) {});
        QVERIFY(execCatalog(ui.dir.filePath("data"),
                            "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 30) "
                            "INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id, position) "
                            "SELECT 'icloud', 'Z' || i, 'PrimarySync', 'album', 'Z ' || i, '', i FROM n;"));
        // In sight it takes one, and the list is read again: long enough to scroll now.
        QPoint at = centreOf(albumRow(ui, "TRIP"));
        dragTile(ui, 5, at);
        release(ui, at);
        const QStringList want = {"album_add TRIP sel-005"};
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_COMPARE(ui.backend->userAlbums().size(), 34);
        QTRY_VERIFY(ui.backend->albumPicker()->idle());
        settle(ui.window);
        auto *scroll = named(ui.root, "sidebarScroll");
        QVERIFY(scroll);
        const qreal top = sceneRect(scroll).top();
        const qreal rowY = sceneRect(albumRow(ui, "TRIP")).center().y();
        const qreal end = scroll->property("contentHeight").toReal() - scroll->height();
        const qreal by = rowY - top / 2; // to the middle of the header
        QVERIFY2(top > 20 && by <= end, qPrintable(QStringLiteral("%1 of %2").arg(by).arg(end)));
        scroll->setProperty("contentY", by);
        settle(ui.window);
        at = centreOf(albumRow(ui, "TRIP"));
        QVERIFY(at.y() > 0 && at.y() < top);
        dragTile(ui, 4, at);
        QVERIFY(ui.backend->dragOutPreparing());
        QCOMPARE(dropHint(ui), QString());
        release(ui, at);
        settle(ui.window);
        QTest::qWait(100);
        QCOMPARE(albumWrites(ui), want);
    }

    // #574, once the files are ready and the system drag runs: the window takes its own drag
    // over the sidebar's rows alone, and nothing of it is ever uploaded. The offscreen platform
    // has no system drag, so there the window gets the events one would send; run with
    // QT_QPA_PLATFORM=vnc, this goes through a real QDrag, as Backend::launchSystemDrag makes it.
    void systemDragOfPhotosGoesOnlyIntoSidebarAlbums() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        openWithAlbums(ui, "album-system-drag", "en", true, {1280, 800}, false, 12,
                       "INSERT INTO albums (source_id, album_id, zone_name, kind, title, can_post) VALUES"
                       " ('icloud_shared', 'PARTY', '', 'shared', 'Party', 1);");
        if (QTest::currentTestFailed())
            return;
        QTRY_VERIFY(ui.backend->canSharedAlbums() && ui.backend->sharedAlbums().size() == 2);
        const bool real = QGuiApplication::platformName() != "offscreen";
        QList<QUrl> urls;
        Qt::DropAction result = Qt::MoveAction;
        ui.backend->setDragLauncher([&](const QList<QUrl> &files, const QImage &) {
            urls = files;
            if (!real)
                return;
            auto *mime = new QMimeData;
            mime->setUrls(files);
            auto *drag = new QDrag(ui.backend.get());
            drag->setMimeData(mime);
            result = drag->exec(Qt::CopyAction, Qt::CopyAction);
        });
        if (!real)
            QVERIFY(named(ui.root, "uploadDropArea")->setProperty("ownSource", QVariant::fromValue<QObject *>(nullptr)));

        // Where the running drag is, and its end.
        QMimeData mime;
        bool entered = false;
        const auto moveTo = [&](const QPoint &at) {
            if (real) {
                QTest::mouseMove(ui.window, at - QPoint(2, 0));
                QTest::mouseMove(ui.window, at);
                return;
            }
            if (!std::exchange(entered, true)) {
                QDragEnterEvent enter(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
                QCoreApplication::sendEvent(ui.window, &enter);
            }
            QDragMoveEvent move(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &move);
        };
        const auto dropAt = [&](const QPoint &at) {
            if (real) {
                release(ui, at);
                return;
            }
            QDropEvent drop(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            drop.ignore();
            QCoreApplication::sendEvent(ui.window, &drop);
            result = drop.isAccepted() ? drop.dropAction() : Qt::IgnoreAction;
            QDragLeaveEvent leave; // as after a drop the window refused
            QCoreApplication::sendEvent(ui.window, &leave);
            entered = false;
        };
        // Drags a photo until its files are handed to the system, then runs `during`, which ends it.
        const auto systemDrag = [&](int photo, const std::function<void()> &during) {
            urls.clear();
            result = Qt::MoveAction;
            auto *tile = ui.visibleTile(tileName(photo));
            const QPoint from = centreOf(tile);
            bool done = false;
            QTimer poll;
            QObject::connect(&poll, &QTimer::timeout, [&] {
                if (urls.isEmpty() || (real && !ui.backend->findChild<QDrag *>()))
                    return;
                poll.stop();
                during();
                done = true;
            });
            settle(ui.window);
            QTest::mouseMove(ui.window, from);
            QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, from);
            poll.start(10);
            QTest::mouseMove(ui.window, from + QPoint(20, 20));
            QTest::mouseMove(ui.window, from + QPoint(30, 30));
            QVERIFY(QTest::qWaitFor([&] { return done; }));
            if (real)
                QTRY_VERIFY(!ui.backend->findChild<QDrag *>());
            else
                release(ui, from);
        };
        const auto nothingShown = [&] {
            return dropHint(ui).isEmpty() && !named(ui.root, "newAlbumDropRow")->isVisible();
        };
        const QPoint grid = centreOf(ui.visibleTile(tileName(9)));
        for (int i : {4, 2})
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);

        systemDrag(2, [&] {
            moveTo(grid);
            QVERIFY(nothingShown());
            moveTo(centreOf(albumRow(ui, "TRIP"))); // also after being refused elsewhere
            QTRY_COMPARE(dropHint(ui), QString("Drop to add 2 items to “Trip”"));
            QVERIFY(albumRow(ui, "TRIP")->property("isDropTarget").toBool());
            QVERIFY(!named(ui.root, "newAlbumDropRow")->isVisible());
            QVERIFY(ui.snapshot("system-over-album"));
            dropAt(centreOf(albumRow(ui, "TRIP")));
        });
        QTRY_COMPARE(result, Qt::CopyAction);
        QStringList want{"album_add TRIP sel-002,sel-004"};
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_COMPARE(ui.backend->noticeMessage(), QString("Added 2 photos to “Trip”."));
        QVERIFY(!albumRow(ui, "TRIP")->property("isDropTarget").toBool());
        QCOMPARE(dropHint(ui), QString());

        // Dropped back on the grid, after passing over an album.
        ui.backend->toggleAlbumFolder("FOLD");
        QTRY_COMPARE(ui.backend->userAlbums().size(), 3);
        settle(ui.window);
        systemDrag(5, [&] {
            moveTo(centreOf(albumRow(ui, "TRIP")));
            moveTo(grid);
            QVERIFY(nothingShown());
            dropAt(grid);
        });
        QTRY_COMPARE(result, Qt::IgnoreAction);
        QVERIFY(!albumRow(ui, "TRIP")->property("isDropTarget").toBool());

        // #779: a Shared Album that takes the user's posts asks first, as the sheet does; only Post sends.
        const auto dropOnParty = [&] {
            systemDrag(5, [&] {
                const QPoint at = centreOf(sharedRow(ui, "PARTY"));
                moveTo(at);
                QTRY_COMPARE(dropHint(ui), QString("Drop to post 1 item to “Party”"));
                QVERIFY(sharedRow(ui, "PARTY")->property("isDropTarget").toBool());
                QVERIFY(ui.snapshot("system-over-shared-album"));
                dropAt(at);
            });
            QTRY_COMPARE(result, Qt::CopyAction);
            QVERIFY(pickerOpens(ui, "albumPickerPostButton"));
            QCOMPARE(pickerDialog(ui)->property("title").toString(), QString("Post 1 Photo to “Party”?"));
            QVERIFY(named(ui.root, "albumPickerPostAudience")->isVisible());
            QVERIFY(!named(ui.root, "albumPickerFilter")->isVisible());
            QVERIFY(ui.snapshot("shared-album-drop-asks"));
        };
        dropOnParty();
        if (QTest::currentTestFailed())
            return;
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));
        QTest::qWait(100);
        QCOMPARE(albumWrites(ui), want);
        dropOnParty();
        if (QTest::currentTestFailed())
            return;
        click(ui.window, named(ui.root, "albumPickerPostButton"));
        QVERIFY(pickerClosed(ui));
        want << "shared_album_add PARTY sel-005";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_COMPARE(ui.backend->noticeMessage(), QString("Posted 1 photo to “Party”."));

        systemDrag(5, [&] {
            const QPoint at = centreOf(sharedRow(ui, "SH1")); // takes no posts
            moveTo(at);
            QTRY_COMPARE(dropHint(ui), QString("This Shared Album doesn’t take photos from Chitra."));
            dropAt(at);
        });
        QTRY_COMPARE(result, Qt::IgnoreAction);
        QCOMPARE(ui.backend->errorMessage(), QString("This Shared Album doesn’t take photos from Chitra."));

        systemDrag(5, [&] {
            const QPoint at = centreOf(albumRow(ui, "FOLD"));
            moveTo(at);
            QTRY_COMPARE(dropHint(ui), QString("Folders hold albums, not photos. Drop on an album inside it."));
            dropAt(at);
        });
        QTRY_COMPARE(result, Qt::IgnoreAction);
        QVERIFY(ui.backend->errorMessage().startsWith("Folders hold albums"));
        QCOMPARE(albumWrites(ui), want); // no album_add and no upload

        systemDrag(5, [&] {
            moveTo(centreOf(albumRow(ui, "FOLD")));
            QTRY_COMPARE(ui.backend->userAlbums().size(), 4);
            settle(ui.window);
            moveTo(centreOf(albumRow(ui, "INNER")));
            dropAt(centreOf(albumRow(ui, "INNER")));
        });
        QTRY_COMPARE(result, Qt::CopyAction);
        want << "album_add INNER sel-005";
        QTRY_COMPARE(albumWrites(ui), want);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #573: select, right-click, Add to album…, type a name, Return.
    void albumPickerAddsTheSelectionToAnAlbum() {
        UiHarness ui;
        openWithAlbums(ui, "album-picker");
        if (QTest::currentTestFailed())
            return;
        auto *loader = qvariant_cast<QQuickItem *>(pickerDialog(ui)->property("contentItem"));
        QVERIFY(loader && !loader->property("active").toBool()); // costs nothing until asked
        for (int i : {4, 2})
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 2);
        ui.backend->toggleAlbumFolder("FOLD"); // Inner is out of sight in the sidebar
        QCOMPARE(ui.backend->userAlbums().size(), 3);

        rightClick(ui.window, ui.visibleTile(tileName(2)));
        QTRY_VERIFY(ui.window->findChild<QObject *>("contextMenu")->property("opened").toBool());
        settle(ui.window);
        auto *item = named(ui.root, "contextMenuItem_addToAlbum");
        QVERIFY(item && item->isVisible() && item->isEnabled());
        QCOMPARE(QAccessible::queryAccessibleInterface(item)->text(QAccessible::Name), QString("Add 2 Photos to an Album…"));
        click(ui.window, item);
        QVERIFY(pickerOpens(ui));
        // Albums only, also from the closed folder: no folder and no Shared Album.
        QCOMPARE(pickerRows(ui), (QStringList{"Inner", "Trip", "Tripod"}));
        QCOMPARE(pickerDialog(ui)->property("title").toString(), QString("Add 2 Photos to an Album"));
        QVERIFY(ui.snapshot("open"));
        // No album is chosen yet: Return right after opening adds to none.
        QCOMPARE(named(ui.root, "albumPickerSheet")->property("highlight").toInt(), -1);
        pressKey(ui.window, Qt::Key_Return);
        settle(ui.window);
        QVERIFY(ui.backend->albumPicker()->asking() && pickerDialog(ui)->property("opened").toBool());

        // Letters that are shortcuts elsewhere are text here, and the photos behind get no keys.
        const bool sidebar = ui.window->property("sidebarOpen").toBool();
        auto *filter = named(ui.root, "albumPickerFilter");
        typeText(ui.window, "aqsfrxip1?");
        QCOMPARE(filter->property("text").toString(), QString("aqsfrxip1?"));
        QVERIFY(pickerRows(ui).isEmpty());
        QCOMPARE(ui.window->property("sidebarOpen").toBool(), sidebar);
        QCOMPARE(ui.backend->selectedCount(), 2);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(!ui.backend->info()->property("open").toBool() && !ui.backend->viewerOpen());
        filter->setProperty("text", QString());
        typeText(ui.window, "TRIP");
        QCOMPARE(pickerRows(ui), (QStringList{"Trip", "Tripod"}));
        QVERIFY(albumWrites(ui).isEmpty());
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(pickerClosed(ui));
        QTRY_COMPARE(albumWrites(ui), QStringList{"album_add TRIP sel-002,sel-004"});
        QTRY_COMPARE(ui.backend->noticeMessage(), QString("Added 2 photos to “Trip”."));
        QCOMPARE(ui.backend->selectedCount(), 2);
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());

        // They are in the album, by identity and by pixels.
        const auto sidebarRow = [&](const QString &album) {
            for (int i = 0; i < ui.backend->userAlbums().size(); ++i)
                if (ui.backend->userAlbums().at(i).toMap().value("albumId").toString() == album)
                    return named(ui.root, QStringLiteral("userAlbum_%1").arg(i));
            return static_cast<QQuickItem *>(nullptr);
        };
        click(ui.window, sidebarRow("TRIP"));
        QTRY_COMPARE(ui.backend->activeAlbumId(), QString("TRIP"));
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        for (int i : {2, 4}) {
            const QColor want = QColor::fromHsv(i * 9, 200, 200);
            ui.verifyTileRenderedColor(tileName(i), [&](const QColor &c) { return sameColor(c, want); }, want.name());
        }

        // The open album isn't offered.
        click(ui.window, ui.visibleTile(tileName(2)));
        pressChar(ui.window, 'a');
        QVERIFY(pickerOpens(ui));
        QCOMPARE(pickerRows(ui), (QStringList{"Inner", "Tripod"}));
        // With two albums Create comes up where New Album was: a double click there doesn't create.
        typeText(ui.window, "Peaks");
        settle(ui.window);
        const QRectF newRow = sceneRect(named(ui.root, "albumPickerNewRow"));
        pressKey(ui.window, Qt::Key_Return);
        settle(ui.window);
        const QPoint create = sceneRect(named(ui.root, "albumPickerCreateButton")).center().toPoint();
        QVERIFY(newRow.contains(create));
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));
        pressChar(ui.window, 'a');
        QVERIFY(pickerOpens(ui));
        typeText(ui.window, "Peaks");
        settle(ui.window);
        doubleClickSlowly(ui, create);
        QVERIFY(ui.backend->albumPicker()->asking());
        QVERIFY(named(ui.root, "albumPickerCreateButton")->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));

        // An empty one says how to fill it.
        QVERIFY(!named(ui.root, "emptyHint")->isVisible());
        click(ui.window, sidebarRow("TRIPOD"));
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QTRY_VERIFY(named(ui.root, "emptyHint")->isVisible());
        QCOMPARE(named(ui.root, "emptyHint")->property("text").toString(),
                 QString("Select photos in the library and press A, or drop files here."));
        ui.backend->openAlbum("icloud_shared", "SH1");
        QTRY_VERIFY(!named(ui.root, "emptyHint")->isVisible());
        QCOMPARE(albumWrites(ui).size(), 1);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A on a photo, in the viewer and its menu, and the selection's button; rows by key and mouse.
    void albumPickerOpensFromEveryPlace() {
        UiHarness ui;
        openWithAlbums(ui, "album-picker-ways");
        if (QTest::currentTestFailed())
            return;
        QStringList want;
        click(ui.window, ui.visibleTile(tileName(3)));
        pressChar(ui.window, 'a');
        QVERIFY(pickerOpens(ui));
        // Down past the last album is New Album, and no further; Up comes back.
        auto *sheet = named(ui.root, "albumPickerSheet");
        for (int i = 0; i < 6; ++i)
            pressKey(ui.window, Qt::Key_Down);
        QVERIFY(sheet->property("newHighlighted").toBool());
        pressKey(ui.window, Qt::Key_Up);
        QCOMPARE(sheet->property("highlight").toInt(), 2);
        QVERIFY(QAccessible::queryAccessibleInterface(named(ui.root, "albumPickerRow_2"))->state().selected);
        pressKey(ui.window, Qt::Key_Return); // Tripod
        QVERIFY(pickerClosed(ui));
        want << "album_add TRIPOD sel-003";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_VERIFY(ui.backend->albumPicker()->idle());
        QVERIFY(!ui.backend->viewerOpen()); // Return went to the sheet alone

        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("sel-004"));
        pressChar(ui.window, 'a');
        QVERIFY(pickerOpens(ui));
        pressKey(ui.window, Qt::Key_Right); // the field's, not the viewer's
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("sel-004"));
        click(ui.window, named(ui.root, "albumPickerRow_1")); // Trip
        QVERIFY(pickerClosed(ui));
        want << "album_add TRIP sel-004";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_VERIFY(ui.backend->albumPicker()->idle());

        click(ui.window, named(ui.root, "viewerMoreButton"));
        QTRY_VERIFY(ui.window->findChild<QObject *>("contextMenu")->property("opened").toBool());
        settle(ui.window);
        click(ui.window, named(ui.root, "contextMenuItem_addToAlbum"));
        QVERIFY(pickerOpens(ui));
        click(ui.window, named(ui.root, "albumPickerRow_0")); // Inner
        QVERIFY(pickerClosed(ui));
        want << "album_add INNER sel-004";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_VERIFY(ui.backend->albumPicker()->idle());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // The menu of one photo is about that photo, whatever had the focus.
        rightClick(ui.window, ui.visibleTile(tileName(7)));
        QTRY_VERIFY(ui.window->findChild<QObject *>("contextMenu")->property("opened").toBool());
        settle(ui.window);
        click(ui.window, named(ui.root, "contextMenuItem_addToAlbum"));
        QVERIFY(pickerOpens(ui));
        // A double click adds once.
        doubleClickSlowly(ui, sceneRect(named(ui.root, "albumPickerRow_2")).center().toPoint());
        QVERIFY(pickerClosed(ui));
        want << "album_add TRIPOD sel-007";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_VERIFY(ui.backend->albumPicker()->idle());

        for (int i : {0, 1})
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);
        click(ui.window, named(ui.root, "selectionAlbumButton"));
        QVERIFY(pickerOpens(ui));
        // New Album, by mouse: its name, then Create.
        typeText(ui.window, "Peaks");
        auto *newRow = named(ui.root, "albumPickerNewRow");
        QCOMPARE(QAccessible::queryAccessibleInterface(newRow)->text(QAccessible::Name), QString("New Album “Peaks”…"));
        click(ui.window, newRow);
        auto *name = named(ui.root, "albumPickerName");
        QVERIFY(name && name->hasActiveFocus());
        QCOMPARE(name->property("selectedText").toString(), QString("Peaks"));
        QCOMPARE(pickerDialog(ui)->property("title").toString(), QString("New Album"));
        QCOMPARE(named(ui.root, "albumPickerCount")->property("text").toString(), QString("2 photos will be added to it."));
        QVERIFY(ui.snapshot("name"));
        typeText(ui.window, " a q ");
        QCOMPARE(name->property("text").toString(), QString(" a q "));
        QTest::qWait(100);
        QCOMPARE(albumWrites(ui), want);
        click(ui.window, named(ui.root, "albumPickerCreateButton"));
        QVERIFY(pickerClosed(ui));
        QTRY_COMPARE(albumWrites(ui).size(), want.size() + 2);
        QCOMPARE(albumWrites(ui).at(want.size()), QString("album_create a q"));
        QVERIFY(albumWrites(ui).last().startsWith("album_add NEW") && albumWrites(ui).last().endsWith(" sel-000,sel-001"));
        QTRY_VERIFY(ui.backend->albumPicker()->idle());
        QCOMPARE(ui.backend->activeView(), QString("all"));
        // The albums are read again after the sheet is done (#714). A sheet lists them as they were
        // when it opened, so one opened before "a q" is in is a row shorter and sits half a row lower.
        QTRY_COMPARE(ui.backend->userAlbums().size(), 5);

        // The second click of a double click on what opened the sheet, landing on an album: adds nothing.
        ui.backend->clearSelection();
        click(ui.window, ui.visibleTile(tileName(3)));
        pressChar(ui.window, 'a');
        QVERIFY(pickerOpens(ui));
        const QPoint onRow = sceneRect(named(ui.root, "albumPickerRow_1")).center().toPoint();
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::ControlModifier, onRow); // wherever that is in the grid
        settle(ui.window);
        ui.backend->clearSelection();
        ui.backend->setFocusedIndex(ui.backend->rowModel()->indexForKey(tileName(3)));
        pressChar(ui.window, 'a');
        QVERIFY(pickerOpens(ui));
        QVERIFY(sceneRect(named(ui.root, "albumPickerRow_1")).contains(onRow));
        QTest::lastMouseTimestamp -= QTest::mouseDoubleClickInterval; // mouseClick adds it to keep clicks apart
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, onRow);
        settle(ui.window);
        QVERIFY(ui.backend->albumPicker()->asking());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));
        QTest::qWait(100);
        QCOMPARE(albumWrites(ui).size(), want.size() + 2);

        // Not for a photo nobody sees: Years and Months show cards, not the focused photo.
        pressChar(ui.window, '1');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        settle(ui.window);
        pressChar(ui.window, 'a');
        settle(ui.window);
        QVERIFY(ui.backend->albumPicker()->idle() && !pickerDialog(ui)->property("visible").toBool());
        ui.backend->toggleSelected(ui.backend->rowModel()->indexForKey(tileName(3))); // a selection is another matter
        pressChar(ui.window, 'a');
        QVERIFY(pickerOpens(ui));
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));
        pressChar(ui.window, '3');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        settle(ui.window);

        // Not in Recently Deleted.
        ui.backend->clearSelection();
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1 WHERE asset_id = 'sel-011';"));
        ui.backend->setView("deleted");
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QTRY_VERIFY(ui.visibleTile(tileName(11)));
        click(ui.window, ui.visibleTile(tileName(11)));
        pressChar(ui.window, 'a');
        settle(ui.window);
        QVERIFY(ui.backend->albumPicker()->idle() && !pickerDialog(ui)->property("visible").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Leaving the sheet, either step, by any way: nothing is sent.
    void albumPickerClosesWithoutWriting() {
        UiHarness ui;
        openWithAlbums(ui, "album-picker-close");
        if (QTest::currentTestFailed())
            return;
        click(ui.window, ui.visibleTile(tileName(3)));
        const auto open = [&](bool naming) {
            pressChar(ui.window, 'a');
            QVERIFY(pickerOpens(ui));
            if (!naming)
                return;
            pressKey(ui.window, Qt::Key_Tab);
            QVERIFY(named(ui.root, "albumPickerNewRow")->hasActiveFocus());
            for (const char key : {'i', 'x', 'p', 'a'}) // not a text field, but not the photos either
                pressChar(ui.window, key);
            QVERIFY(!ui.backend->info()->property("open").toBool());
            QCOMPARE(ui.backend->selectedCount(), 0);
            QCOMPARE(ui.backend->activeView(), QString("all"));
            QVERIFY(pickerDialog(ui)->property("opened").toBool());
            pressKey(ui.window, Qt::Key_Return);
            QVERIFY(named(ui.root, "albumPickerName")->hasActiveFocus());
            QVERIFY(!named(ui.root, "albumPickerCreateButton")->isEnabled()); // no name yet
            pressKey(ui.window, Qt::Key_Return);
            typeText(ui.window, "Peaks");
            QVERIFY(named(ui.root, "albumPickerCreateButton")->isEnabled());
        };
        for (const bool naming : {false, true}) {
            open(naming);
            if (QTest::currentTestFailed())
                return;
            // Outside: it stays, with what was typed.
            QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
            settle(ui.window);
            QVERIFY(pickerDialog(ui)->property("opened").toBool());
            QCOMPARE(ui.backend->selectedCount(), 0);
            pressKey(ui.window, Qt::Key_Escape);
            QVERIFY(pickerClosed(ui));
            QVERIFY(ui.backend->albumPicker()->idle());
            open(naming);
            if (QTest::currentTestFailed())
                return;
            click(ui.window, named(ui.root, naming ? "albumPickerNameCancelButton" : "albumPickerCancelButton"));
            QVERIFY(pickerClosed(ui));
            QTRY_VERIFY(ui.hasVisibleLibraryFocus());
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), tileName(3));
        }

        // What belongs to the click or key that got here chooses nothing: the rest of a double click
        // on New Album, and a held Return.
        open(false);
        typeText(ui.window, "Peaks");
        settle(ui.window);
        const QPoint at = sceneRect(named(ui.root, "albumPickerNewRow")).center().toPoint();
        doubleClickSlowly(ui, at);
        const auto held = [&] {
            QKeyEvent event(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, "\r", true);
            QCoreApplication::sendEvent(ui.window, &event);
        };
        QVERIFY(named(ui.root, "albumPickerName") && named(ui.root, "albumPickerName")->hasActiveFocus());
        held();
        QVERIFY(ui.backend->albumPicker()->asking());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));
        open(false);
        pressKey(ui.window, Qt::Key_Down); // an album is highlighted
        held();
        QVERIFY(ui.backend->albumPicker()->asking());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));

        // Typed ahead, before the sheet is there: not a shortcut either.
        pressChar(ui.window, 'a');
        pressChar(ui.window, 'x');
        QCOMPARE(ui.backend->selectedCount(), 0);
        QVERIFY(pickerOpens(ui));
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));

        // iCloud's libraries close: it waits, choosing nothing, and says so.
        open(false);
        const auto setMode = [&](const QByteArray &mode) { return writeFile(ui.dir.filePath("upload.mode"), mode); };
        QVERIFY(setMode("libraries_closed"));
        ui.backend->refreshNow();
        QTRY_VERIFY(named(ui.root, "albumPickerBlocked")->isVisible());
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(ui.backend->albumPicker()->asking());
        QVERIFY(setMode("libraries_fail"));
        ui.backend->refreshNow();
        QVERIFY(pickerClosed(ui));
        QTest::qWait(100);
        QVERIFY(albumWrites(ui).isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #632: Shared Albums that take posts are listed below the user's own, and choosing one only asks.
    void sharedAlbumAsksBeforePosting_data() {
        QTest::addColumn<QString>("language");
        QTest::newRow("en") << "en";
        QTest::newRow("ar") << "ar";
    }
    void sharedAlbumAsksBeforePosting() {
        QFETCH(QString, language);
        UiHarness ui;
        openWithAlbums(ui, "album-post-" + language, language, true, {1280, 800}, false, 12,
                       postable() + "UPDATE assets SET zone_name = 'Elsewhere' WHERE asset_id = 'sel-006';");
        if (QTest::currentTestFailed())
            return;
        QTRY_VERIFY(ui.backend->canSharedAlbums() && ui.backend->sharedAlbums().size() == 6);
        for (int i : {4, 2, 6})
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);
        const auto open = [&](const QString &typed) {
            pressChar(ui.window, 'a');
            const bool opened = pickerOpens(ui);
            typeText(ui.window, typed);
            settle(ui.window);
            return opened;
        };
        const auto heading = [&]() -> QQuickItem * { // the one that shows
            QQuickItem *shown = nullptr;
            int count = 0;
            for (QQuickItem *entry : named(ui.root, "albumPickerList")->property("contentItem").value<QQuickItem *>()->childItems())
                for (QQuickItem *item : entry->childItems())
                    if (item->objectName() == "albumPickerSharedHeading" && item->isVisible()) {
                        shown = item;
                        ++count;
                    }
            return count == 1 ? shown : nullptr;
        };
        const auto row = [&](int i) { return named(ui.root, QStringLiteral("albumPickerRow_%1").arg(i)); };
        const auto held = [&] {
            QKeyEvent event(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, "\r", true);
            QCoreApplication::sendEvent(ui.window, &event);
            settle(ui.window);
        };
        const auto asks = [&] { // the step is up, and nothing was sent
            auto *post = named(ui.root, "albumPickerPostButton");
            return ui.backend->albumPicker()->asking() && post && post->isVisible() && albumWrites(ui).isEmpty();
        };

        QVERIFY(open({}));
        QCOMPARE(pickerRows(ui), (QStringList{"Inner", "Trip", "Tripod", "Games", "Trip party", "Week 1", "Week 2", "Week 3"}));
        QVERIFY(heading());
        QCOMPARE(heading()->property("text").toString(), QCoreApplication::translate("AlbumPickerSheet", "Shared Albums"));
        QVERIFY(sceneRect(heading()).top() >= sceneRect(row(2)).bottom() - 0.5);
        QVERIFY(sceneRect(heading()).bottom() <= sceneRect(row(3)).top() + 0.5);
        QVERIFY(ui.snapshot("list"));
        // A click on the heading chooses nothing.
        click(ui.window, heading());
        QVERIFY(ui.backend->albumPicker()->asking() && named(ui.root, "albumPickerList")->isVisible());
        // The arrows go through both groups and New Album as one list, from nothing at all.
        auto *sheet = named(ui.root, "albumPickerSheet");
        named(ui.root, "albumPickerFilter")->forceActiveFocus();
        QCOMPARE(sheet->property("highlight").toInt(), -1);
        for (int i = 0; i < 4; ++i)
            pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(sheet->property("highlight").toInt(), 3);
        QVERIFY(QAccessible::queryAccessibleInterface(row(3))->state().selected);
        for (int i = 0; i < 8; ++i)
            pressKey(ui.window, Qt::Key_Down);
        QVERIFY(sheet->property("newHighlighted").toBool());

        typeText(ui.window, "tri");
        QCOMPARE(pickerRows(ui), (QStringList{"Trip", "Tripod", "Trip party"}));
        QVERIFY(heading() && sceneRect(heading()).bottom() <= sceneRect(row(2)).top() + 0.5);
        typeText(ui.window, "po");
        QCOMPARE(pickerRows(ui), QStringList{"Tripod"});
        QVERIFY(!heading());
        named(ui.root, "albumPickerFilter")->setProperty("text", QString());
        typeText(ui.window, "tri");
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Down);
        held();
        QVERIFY(named(ui.root, "albumPickerList")->isVisible());
        pressKey(ui.window, Qt::Key_Return);
        settle(ui.window);
        QVERIFY(asks());
        auto *post = named(ui.root, "albumPickerPostButton");
        QVERIFY(post->hasActiveFocus());
        QCOMPARE(pickerDialog(ui)->property("title").toString(),
                 QCoreApplication::translate("Main", "Post %Ln Photos to “%1”?", nullptr, 2).arg("Trip party"));
        for (const auto &[name, text] : {std::pair<const char *, const char *>
                 {"albumPickerPostAudience", "Everyone in this album will see them."},
                 {"albumPickerPostLocation", "The location saved in a photo is shared with it."}}) {
            QVERIFY(named(ui.root, name)->isVisible());
            QCOMPARE(named(ui.root, name)->property("text").toString(), QCoreApplication::translate("AlbumPickerSheet", text));
        }
        QVERIFY(named(ui.root, "albumPickerPostLeftOut")->isVisible());
        QVERIFY(ui.snapshot("ask"));
        const QRectF frame = sceneRect(qvariant_cast<QQuickItem *>(pickerDialog(ui)->property("background")));
        const QRectF cancel = sceneRect(named(ui.root, "albumPickerPostCancelButton"));
        QVERIFY(frame.contains(sceneRect(post)) && frame.contains(cancel) && !cancel.intersects(sceneRect(post)));
        QCOMPARE(cancel.center().x() < sceneRect(post).center().x(), language != "ar");
        const QPoint onPost = sceneRect(post).center().toPoint();

        // The Return that chose the album, still held, isn't an answer.
        held();
        QVERIFY(asks());
        // Outside: it stays.
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, QPoint(5, 5));
        settle(ui.window);
        QVERIFY(asks());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));
        QVERIFY(ui.backend->albumPicker()->idle());
        QCOMPARE(ui.backend->selectedCount(), 3);

        // Post comes up under the row that was clicked: the second click of a double click isn't one on it.
        QVERIFY(open({}));
        int under = -1;
        for (int i = 3; i < 8; ++i)
            if (sceneRect(row(i)).contains(onPost))
                under = i;
        QVERIFY(under >= 0);
        doubleClickSlowly(ui, onPost);
        QVERIFY(asks());
        QVERIFY(sceneRect(named(ui.root, "albumPickerPostButton")).contains(onPost));
        click(ui.window, named(ui.root, "albumPickerPostCancelButton"));
        QVERIFY(pickerClosed(ui));
        QVERIFY(ui.backend->albumPicker()->idle());
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());

        // Not connected for a moment: Post waits, and Escape still leaves.
        const auto setMode = [&](const QByteArray &mode) { return writeFile(ui.dir.filePath("upload.mode"), mode); };
        QVERIFY(open("party"));
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(asks());
        QVERIFY(setMode("libraries_closed"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!named(ui.root, "albumPickerPostButton")->isEnabled());
        QTRY_VERIFY(named(ui.root, "albumPickerPostBlocked")->isVisible());
        pressKey(ui.window, Qt::Key_Return);
        click(ui.window, named(ui.root, "albumPickerPostButton"));
        QVERIFY(asks());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));
        QTest::qWait(100);
        QVERIFY(albumWrites(ui).isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Post sends once, by click or key; the iCloud menu shows how far it is and stops it.
    void postingShowsInTheICloudMenuAndStops() {
        UiHarness ui;
        openWithAlbums(ui, "album-posting", "en", true, {1280, 800}, false, 12,
                       postable() + "UPDATE albums SET title = '" + QByteArray(500, 'x') + "' WHERE album_id = 'GAMES';");
        if (QTest::currentTestFailed())
            return;
        QTRY_VERIFY(ui.backend->canSharedAlbums() && ui.backend->sharedAlbums().size() == 6);
        const auto setMode = [&](const QByteArray &mode) { return writeFile(ui.dir.filePath("upload.mode"), mode); };
        for (int i : {4, 2, 5})
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);
        const auto ask = [&] {
            pressChar(ui.window, 'a');
            if (!pickerOpens(ui))
                return false;
            typeText(ui.window, "party");
            pressKey(ui.window, Qt::Key_Return);
            settle(ui.window);
            return named(ui.root, "albumPickerPostButton")->isVisible() && ui.backend->albumPicker()->asking();
        };
        QVERIFY(ask());
        click(ui.window, named(ui.root, "albumPickerPostButton"));
        QVERIFY(pickerClosed(ui));
        QStringList want{"shared_album_add PARTY sel-002,sel-004,sel-005"};
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_COMPARE(ui.backend->noticeMessage(), QString("Posted 3 photos to “Trip party”."));
        QCOMPARE(named(ui.root, "syncHeader")->property("postText").toString(), QString());

        QVERIFY(setMode("add_holds"));
        QVERIFY(ask());
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(pickerClosed(ui));
        want << want.first();
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_COMPARE(ui.backend->albumPicker()->postDone(), 1);
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QTRY_COMPARE(named(ui.root, "syncHeader")->property("coreState").toString(), QString("syncing"));
        QVERIFY(named(ui.root, "syncDot")->isVisible() && !named(ui.root, "syncHeader")->property("longSync").toBool()); // at once
        status->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        QCOMPARE(popup->findChild<QQuickItem *>("syncStatusLabel")->property("text").toString(),
                 QString("Posting 2 of 3 to “Trip party”…"));
        auto *stop = popup->findChild<QQuickItem *>("stopPostingAction");
        QTRY_VERIFY(stop && stop->isVisible() && stop->hasActiveFocus()); // the first in the menu
        QCOMPARE(stop->property("text").toString(), QString("Stop Posting"));
        settle(ui.window);
        QVERIFY(ui.snapshot("menu"));

        // iCloud takes its time over the photo that is out: it says so, and takes no second press.
        QVERIFY(setMode("add_settles"));
        pressKey(ui.window, Qt::Key_Return);
        want << "shared_album_cancel";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_VERIFY(!popup->property("visible").toBool());
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(stop->isVisible() && !stop->isEnabled());
        QCOMPARE(stop->property("text").toString(), QString("Stopping…"));
        click(ui.window, stop);
        QVERIFY(setMode(""));
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->noticeMessage(), QString("Stopped: 1 photo was posted to “Trip party”."));
        QTRY_VERIFY(!stop->isVisible());
        QTest::qWait(100);
        QCOMPARE(albumWrites(ui), want);

        // A run the sidecar couldn't start: nothing was posted, and the picker is free again. A long
        // title is shortened in what is said of it.
        QVERIFY(setMode("add_raises"));
        pressKey(ui.window, Qt::Key_Escape); // the iCloud menu, still open
        QTRY_VERIFY(!popup->property("visible").toBool());
        pressChar(ui.window, 'a');
        QVERIFY(pickerOpens(ui));
        typeText(ui.window, "xxxx");
        pressKey(ui.window, Qt::Key_Return);
        settle(ui.window);
        QVERIFY(named(ui.root, "albumPickerPostButton")->isVisible());
        click(ui.window, named(ui.root, "albumPickerPostButton"));
        QVERIFY(pickerClosed(ui));
        want << "shared_album_add GAMES sel-002,sel-004,sel-005";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_COMPARE(ui.backend->errorMessage(),
                     QString("3 photos couldn’t be posted to “%1…”.").arg(QString(79, u'x')));
        QVERIFY(ui.backend->albumPicker()->idle());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #670: the sidecar posts files dropped on a Shared Album once they are uploaded. The iCloud menu says
    // how far it is, as for the sheet's posts, but offers no Stop Posting: nothing here can stop those.
    void postsOfDroppedFilesShowInTheICloudMenuWithoutStop() {
        UiHarness ui;
        openWithAlbums(ui, "album-posting-uploads", "en", true, {1280, 800}, false, 12, postable());
        if (QTest::currentTestFailed())
            return;
        QTRY_VERIFY(ui.backend->canPostFiles() && ui.backend->sharedAlbums().size() == 6);
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "post_holds"));
        ui.backend->uploads()->addPaths({sourcePath("fixtures/cc0/001-matterhorn-sunset.jpg"),
                                         sourcePath("fixtures/cc0/002-copenhagen-nyhavn.jpg")}, "PARTY");
        auto *dialog = ui.window->findChild<QObject *>("uploadConfirmDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "uploadConfirmAddButton")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->albumPicker()->postingUploads());
        QTRY_COMPARE(ui.backend->albumPicker()->postDone(), 1);
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QTRY_COMPARE(named(ui.root, "syncHeader")->property("coreState").toString(), QString("syncing"));
        status->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        QCOMPARE(popup->findChild<QQuickItem *>("syncStatusLabel")->property("text").toString(),
                 QString("Posting 2 of 2 to “Trip party”…"));
        auto *stop = popup->findChild<QQuickItem *>("stopPostingAction");
        QVERIFY(stop);
        settle(ui.window);
        QVERIFY(!stop->isVisible());

        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popup->property("visible").toBool());
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), ""));
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->noticeMessage(), QString("Posted 2 photos to “Trip party”."));
        QVERIFY(!ui.backend->albumPicker()->posting());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #686: photos iCloud isn't ready to put in an album wait for a later sync. The iCloud menu says
    // so until then, and its Cancel, reached from the keyboard, sends one command and clears the line.
    void waitingAddsShowInTheICloudMenuAndCancel() {
        UiHarness ui;
        openWithAlbums(ui, "album-waiting");
        if (QTest::currentTestFailed())
            return;
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "add_waits:2"));
        for (int i : {4, 2})
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);
        pressChar(ui.window, 'a');
        QVERIFY(pickerOpens(ui));
        typeText(ui.window, "inner");
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(pickerClosed(ui));
        QStringList want{"album_add INNER sel-002,sel-004"};
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_COMPARE(ui.backend->noticeMessage(), QString("2 photos will be added to “Inner” later."));
        auto *header = named(ui.root, "syncHeader");
        QTRY_COMPARE(header->property("waitingText").toString(), QString("2 photos waiting to be added to “Inner”"));
        QCOMPARE(header->property("coreState").toString(), QString("connected")); // nothing runs meanwhile

        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        status->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        auto *label = popup->findChild<QQuickItem *>("waitingAddsLabel");
        QVERIFY(label && label->isVisible());
        QCOMPARE(label->property("text").toString(), QString("2 photos waiting to be added to “Inner”"));
        auto *cancel = popup->findChild<QQuickItem *>("cancelWaitingAddsAction");
        QTRY_VERIFY(cancel && cancel->isVisible() && cancel->hasActiveFocus()); // the first in the menu
        QCOMPARE(cancel->property("text").toString(), QString("Cancel Adding"));
        settle(ui.window);
        QVERIFY(ui.snapshot("menu"));
        // A sync adds them while the menu is open: the focus goes to what is still there.
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "waiting_added"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!cancel->isVisible());
        QVERIFY(popup->property("opened").toBool());
        auto *refresh = popup->findChild<QQuickItem *>("syncRefreshAction");
        QTRY_VERIFY(refresh && refresh->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popup->property("visible").toBool());
        // Waiting again; Cancel Adding sends the cancel.
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "add_waits:2"));
        QTRY_COMPARE(ui.backend->selectedCount(), 2); // still the two of the first add
        pressChar(ui.window, 'a');
        QVERIFY(pickerOpens(ui));
        typeText(ui.window, "inner");
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(pickerClosed(ui));
        want << "album_add INNER sel-002,sel-004";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_COMPARE(ui.backend->waitingAlbumAdds(), 2);
        status->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_VERIFY(cancel->isVisible() && cancel->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        want << "album_waiting_cancel";
        QTRY_COMPARE(albumWrites(ui), want);
        QTRY_VERIFY(!popup->property("visible").toBool());
        QTRY_COMPARE(ui.backend->waitingAlbumAdds(), 0);
        QCOMPARE(header->property("waitingText").toString(), QString());
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(!label->isVisible() && !cancel->isVisible());
        QTest::qWait(100);
        QCOMPARE(albumWrites(ui), want);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The sidebar's + makes an empty album and opens it, also when there is none yet.
    void newAlbumFromTheSidebar_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("albums");
        QTest::newRow("en-first") << "en" << false;
        QTest::newRow("en") << "en" << true;
        QTest::newRow("ru") << "ru" << true;
        QTest::newRow("ar") << "ar" << true;
    }
    void newAlbumFromTheSidebar() {
        QFETCH(QString, language);
        QFETCH(bool, albums);
        UiHarness ui;
        openWithAlbums(ui, "album-new-" + language, language, albums);
        if (QTest::currentTestFailed())
            return;
        auto *button = named(ui.root, "newAlbumButton");
        auto *heading = named(ui.root, "myAlbumsHeading");
        auto *sort = named(ui.root, "albumSortCombo");
        QTRY_VERIFY(button->isVisible() && heading->isVisible());
        QCOMPARE(sort->isVisible(), albums);
        settle(ui.window);
        QVERIFY(!sceneRect(button).intersects(sceneRect(heading)));
        if (albums) {
            QVERIFY(!sceneRect(button).intersects(sceneRect(sort)));
            QCOMPARE(sceneRect(button).center().x() < sceneRect(sort).center().x(), language != "ar");
        }
        QCOMPARE(QAccessible::queryAccessibleInterface(button)->text(QAccessible::Name),
                 QCoreApplication::translate("Main", "New Album"));
        QVERIFY(ui.snapshot("sidebar"));
        ui.backend->toggleSelected(0); // a selection isn't what + is about
        click(ui.window, button);
        QVERIFY(pickerOpens(ui, "albumPickerName"));
        QVERIFY(!named(ui.root, "albumPickerCount")->isVisible());
        QVERIFY(ui.snapshot("name"));
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(pickerClosed(ui));
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());

        // By keyboard: Return on it is its own, not the photo's.
        button->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(pickerOpens(ui, "albumPickerName"));
        QVERIFY(!ui.backend->viewerOpen());
        typeText(ui.window, "Quiet days");
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(pickerClosed(ui));
        QTRY_COMPARE(ui.backend->activeAlbumTitle(), QString("Quiet days"));
        QCOMPARE(ui.backend->activeView(), QString("album"));
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QCOMPARE(albumWrites(ui), QStringList{"album_create Quiet days"});
        const auto listed = [&] {
            for (int i = 0; i < ui.backend->userAlbums().size(); ++i) {
                auto *row = named(ui.root, QStringLiteral("userAlbum_%1").arg(i));
                if (row && row->isVisible() && mapProperty(row, "modelData").value("title").toString() == "Quiet days")
                    return row->property("isActiveAlbum").toBool();
            }
            return false;
        };
        QTRY_VERIFY(listed());
        QVERIFY(ui.snapshot("empty"));

        // Without the libraries nothing can be made, and the + that goes doesn't keep the keyboard.
        button->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(button->hasActiveFocus() && ui.window->property("headerControlFocused").toBool());
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "libraries_closed"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!button->isVisible());
        QTRY_VERIFY(!button->hasActiveFocus() && !ui.window->property("headerControlFocused").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    static QObject *deleteAlbumDialog(const UiHarness &ui) { return ui.window->findChild<QObject *>("deleteAlbumDialog"); }
    static QObject *albumMenu(const UiHarness &ui) { return ui.window->findChild<QObject *>("albumContextMenu"); }
    // The sidebar row of an album in My Albums.
    static QQuickItem *albumRow(const UiHarness &ui, const QString &albumId) {
        for (int i = 0; i < ui.backend->userAlbums().size(); ++i)
            if (auto *row = named(ui.root, QStringLiteral("userAlbum_%1").arg(i));
                row && mapProperty(row, "modelData").value("albumId").toString() == albumId)
                return row;
        return nullptr;
    }
    static QQuickItem *sharedRow(const UiHarness &ui, const QString &albumId) {
        for (int i = 0; i < ui.backend->sharedAlbums().size(); ++i)
            if (auto *row = named(ui.root, QStringLiteral("sharedAlbum_%1").arg(i));
                row && mapProperty(row, "modelData").value("albumId").toString() == albumId)
                return row;
        return nullptr;
    }
    // Right-click, Delete Album…: whether the question is up, with Cancel focused.
    static bool askToDelete(const UiHarness &ui, const QString &albumId) {
        rightClick(ui.window, albumRow(ui, albumId));
        if (!QTest::qWaitFor([&] { return albumMenu(ui)->property("opened").toBool(); }))
            return false;
        settle(ui.window);
        click(ui.window, named(ui.root, "contextMenuItem_deleteAlbum"));
        const bool asked = QTest::qWaitFor([&] {
            auto *cancel = named(ui.root, "deleteAlbumCancelButton");
            return deleteAlbumDialog(ui)->property("opened").toBool() && cancel && cancel->hasActiveFocus();
        });
        settle(ui.window);
        return asked;
    }

    void deleteAlbumFromTheSidebar_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QSize>("size");
        QTest::newRow("dark-en") << "en" << false << QSize(1280, 800);
        QTest::newRow("light-ar-minimum") << "ar" << true << QSize(720, 480);
    }

    // #672: right-click, Delete Album…, and only Delete deletes: that album, once.
    void deleteAlbumFromTheSidebar() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, size);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        openWithAlbums(ui, "delete-album-" + QString::fromLatin1(QTest::currentDataTag()), language, true, {1280, 800}, light);
        if (QTest::currentTestFailed())
            return;
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        settle(ui.window);
        const auto closed = [&] {
            return QTest::qWaitFor([&] { return !deleteAlbumDialog(ui)->property("visible").toBool(); });
        };
        QVERIFY(ui.window->property("deleteAlbumSheet").value<QObject *>() == nullptr); // costs nothing until asked

        // A folder has no menu, nor has an empty Shared Album that takes no posts.
        for (auto *row : {albumRow(ui, "FOLD"), named(ui.root, "sharedAlbum_0")}) {
            rightClick(ui.window, row);
            settle(ui.window);
            QVERIFY(!albumMenu(ui)->property("visible").toBool());
        }
        QCOMPARE(ui.backend->activeView(), QString("all"));

        rightClick(ui.window, albumRow(ui, "TRIP"));
        QTRY_VERIFY(albumMenu(ui)->property("opened").toBool());
        settle(ui.window);
        for (const char *item : {"addPhotos", "addFolder", "pasteIntoAlbum", "deleteAlbum"})
            QVERIFY2(named(ui.root, QStringLiteral("contextMenuItem_") + item), item);
        QVERIFY(ui.snapshot("menu"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!albumMenu(ui)->property("visible").toBool());

        // Return right after it opens, Escape and Cancel all leave the album alone.
        QVERIFY(askToDelete(ui, "TRIP"));
        QVERIFY(ui.snapshot("dialog"));
        QCOMPARE(named(ui.root, "deleteAlbumText")->property("text").toString(),
                 QCoreApplication::translate("Main", "Delete “%1”?").arg("Trip"));
        QVERIFY(ui.window->property("dialogTyping").toBool());
        const bool sidebar = ui.window->property("sidebarOpen").toBool();
        pressChar(ui.window, 's'); // a shortcut elsewhere
        QCOMPARE(ui.window->property("sidebarOpen").toBool(), sidebar);
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(closed());
        QVERIFY(askToDelete(ui, "TRIP"));
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(closed());
        QVERIFY(askToDelete(ui, "TRIP"));
        click(ui.window, named(ui.root, "deleteAlbumCancelButton"));
        QVERIFY(closed());
        QTest::qWait(100);
        QVERIFY(albumWrites(ui).isEmpty());
        QVERIFY(!ui.backend->deletingAlbum() && !ui.backend->viewerOpen());

        // A double click on Delete Album… where Delete comes up asks, and nothing more.
        QVERIFY(askToDelete(ui, "INNER"));
        const QPoint confirmAt = sceneRect(named(ui.root, "deleteAlbumConfirmButton")).center().toPoint();
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(closed());
        rightClick(ui.window, albumRow(ui, "INNER"));
        QTRY_VERIFY(albumMenu(ui)->property("opened").toBool());
        settle(ui.window);
        const QPoint itemAt = sceneRect(named(ui.root, "contextMenuItem_deleteAlbum")).center().toPoint();
        albumMenu(ui)->setProperty("x", albumMenu(ui)->property("x").toReal() + confirmAt.x() - itemAt.x());
        albumMenu(ui)->setProperty("y", albumMenu(ui)->property("y").toReal() + confirmAt.y() - itemAt.y());
        settle(ui.window);
        QCOMPARE(sceneRect(named(ui.root, "contextMenuItem_deleteAlbum")).center().toPoint(), confirmAt);
        doubleClickSlowly(ui, confirmAt);
        QTRY_VERIFY(deleteAlbumDialog(ui)->property("opened").toBool());
        QTest::qWait(100);
        QVERIFY(albumWrites(ui).isEmpty());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(closed());

        // Another album than the open one: the view stays.
        click(ui.window, albumRow(ui, "TRIP"));
        QTRY_COMPARE(ui.backend->activeAlbumId(), QString("TRIP"));
        QVERIFY(askToDelete(ui, "INNER"));
        doubleClickSlowly(ui, sceneRect(named(ui.root, "deleteAlbumConfirmButton")).center().toPoint());
        QVERIFY(closed());
        QTRY_COMPARE(albumWrites(ui), QStringList{"album_delete INNER"});
        QTRY_VERIFY(!albumRow(ui, "INNER"));
        QTRY_VERIFY(!ui.backend->deletingAlbum());
        QCOMPARE(ui.backend->activeAlbumId(), QString("TRIP"));

        // The open one: the library shows.
        QVERIFY(askToDelete(ui, "TRIP"));
        click(ui.window, named(ui.root, "deleteAlbumConfirmButton"));
        QVERIFY(closed());
        QTRY_COMPARE(albumWrites(ui), (QStringList{"album_delete INNER", "album_delete TRIP"}));
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        QTRY_COMPARE(ui.backend->noticeMessage(), QCoreApplication::translate("Main", "Deleted “%1”.").arg("Trip"));
        QTRY_VERIFY(!albumRow(ui, "TRIP") && albumRow(ui, "TRIPOD") && albumRow(ui, "FOLD"));
        QTRY_COMPARE(ui.backend->totalCount(), 12);
        const QColor want = QColor::fromHsv(9, 200, 200);
        ui.verifyTileRenderedColor(tileName(1), [&](const QColor &c) { return sameColor(c, want); }, want.name());
        QVERIFY(ui.snapshot("deleted"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // What the question is about can go away while it is up; and the menu follows what iCloud takes.
    void deleteAlbumQuestionEndsWithItsAlbumOrTheConnection() {
        UiHarness ui;
        openWithAlbums(ui, "delete-album-ends");
        if (QTest::currentTestFailed())
            return;
        const auto sync = [&](const char *mode) {
            QVERIFY(writeFile(ui.dir.filePath("upload.mode"), mode));
            ui.backend->refreshNow();
        };
        QVERIFY(askToDelete(ui, "TRIP"));
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE albums SET is_deleted = 1 WHERE album_id = 'TRIPOD';"));
        sync("albums_updated");
        QTRY_VERIFY(!albumRow(ui, "TRIPOD"));
        QVERIFY(deleteAlbumDialog(ui)->property("opened").toBool()); // another album's end is nothing to it
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE albums SET is_deleted = 1 WHERE album_id = 'TRIP';"));
        sync("albums_updated");
        QTRY_VERIFY(!deleteAlbumDialog(ui)->property("visible").toBool());

        QVERIFY(askToDelete(ui, "INNER"));
        sync("libraries_closed");
        QTRY_VERIFY(!deleteAlbumDialog(ui)->property("visible").toBool());
        QVERIFY(!ui.backend->canAlbums());
        rightClick(ui.window, albumRow(ui, "INNER"));
        settle(ui.window);
        QVERIFY(!albumMenu(ui)->property("visible").toBool());

        // Albums but no uploads: Delete Album… alone. Not while one is being deleted.
        sync("albums_only");
        QTRY_VERIFY(ui.backend->canAlbums() && !ui.backend->canUpload());
        QVERIFY(albumWrites(ui).isEmpty());
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "delete_silent"));
        rightClick(ui.window, albumRow(ui, "INNER"));
        QTRY_VERIFY(albumMenu(ui)->property("opened").toBool());
        settle(ui.window);
        const auto offered = [&] {
            QStringList out;
            for (const QVariant &item : albumMenu(ui)->property("normalizedItems").toList())
                out << item.toMap().value("id").toString();
            return out;
        };
        QCOMPARE(offered(), (QStringList{"renameAlbum", "deleteAlbum"}));
        click(ui.window, named(ui.root, "contextMenuItem_deleteAlbum"));
        QTRY_VERIFY(deleteAlbumDialog(ui)->property("opened").toBool());
        click(ui.window, named(ui.root, "deleteAlbumConfirmButton"));
        QTRY_VERIFY(ui.backend->deletingAlbum());
        QCOMPARE(offered(), QStringList());
        QTRY_COMPARE(albumWrites(ui), QStringList{"album_delete INNER"});
        QVERIFY(albumRow(ui, "INNER")); // until iCloud confirms it
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The ids in the album menu, top to bottom.
    static QStringList albumMenuItems(const UiHarness &ui) {
        QStringList out;
        for (const QVariant &item : albumMenu(ui)->property("normalizedItems").toList())
            if (const QString id = item.toMap().value("id").toString(); !id.isEmpty())
                out << id;
        return out;
    }

    // A Shared Album that takes the user's posts has the same ways in as an album of their own (Q74),
    // from the menu of its row, and each asks before anything is sent. One that takes none offers only
    // Export Album…, and the menu follows what iCloud takes while it is open.
    void addFilesFromASharedAlbumsMenu() {
        UiHarness ui;
        openWithAlbums(ui, "shared-album-menu", "en", true, {1280, 800}, false, 12, postable()
            + "INSERT INTO assets (source_id, asset_id, master_id, capture_epoch_ms, local_day)"
              " SELECT 'icloud_shared', 'sh-' || substr(asset_id, 7), asset_id, capture_epoch_ms, local_day FROM assets"
              " WHERE asset_id < 'sel-002';"
              "INSERT INTO album_assets (source_id, album_id, asset_id)"
              " SELECT 'icloud_shared', 'SH1', asset_id FROM assets WHERE source_id = 'icloud_shared';");
        if (QTest::currentTestFailed())
            return;
        QTRY_VERIFY(ui.backend->canPostFiles() && ui.backend->sharedAlbums().size() == 6);
        const QStringList ways{"addPhotos", "addFolder", "pasteIntoAlbum"};
        const auto openMenu = [&](const QString &albumId) {
            rightClick(ui.window, sharedRow(ui, albumId));
            const bool opened = QTest::qWaitFor([&] { return albumMenu(ui)->property("opened").toBool(); });
            settle(ui.window);
            return opened && albumMenu(ui)->property("albumId").toString() == albumId;
        };
        QVERIFY(openMenu("SH1"));
        QCOMPARE(albumMenuItems(ui), QStringList{"exportAlbum"});
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!albumMenu(ui)->property("visible").toBool());

        // Each way in asks about that album, with another view open, and sends nothing by itself.
        const QString photo = sourcePath("fixtures/cc0/001-matterhorn-sunset.jpg");
        QVERIFY(QDir(ui.dir.path()).mkdir("folder"));
        // A file of its own for each, so that one way in can't pass for another.
        const QString inFolder = ui.dir.filePath("folder/one.jpg");
        const QString copied = sourcePath("fixtures/cc0/003-kyoto-blossoms-live.jpg");
        QVERIFY(QFile::copy(sourcePath("fixtures/cc0/002-copenhagen-nyhavn.jpg"), inFolder));
        QVERIFY(QFile::exists(copied));
        ui.picker.nextFiles = {photo};
        for (int i = 0; i < 2; ++i) // cancelled, then posted
            ui.picker.enqueueDirectory(ui.dir.filePath("folder"));
        auto *mime = new QMimeData;
        mime->setUrls({QUrl::fromLocalFile(copied)});
        QGuiApplication::clipboard()->setMimeData(mime);
        auto *dialog = ui.window->findChild<QObject *>("uploadConfirmDialog");
        const auto asks = [&](const QString &way) {
            click(ui.window, named(ui.root, "contextMenuItem_" + way));
            return QTest::qWaitFor([&] {
                auto *post = named(ui.root, "uploadConfirmAddButton");
                return dialog->property("opened").toBool() && post && post->hasActiveFocus();
            });
        };
        for (const QString &way : ways) {
            QVERIFY(openMenu("PARTY")); // an empty one
            QCOMPARE(albumMenuItems(ui), ways);
            if (way == ways.first())
                QVERIFY(ui.snapshot("menu"));
            QVERIFY2(asks(way), qPrintable(way + ": " + ui.backend->errorMessage()));
            QCOMPARE(ui.backend->uploads()->confirmText(), QString("Post 1 file to “Trip party”?"));
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!dialog->property("visible").toBool());
        }
        QVERIFY(albumWrites(ui).isEmpty());

        const auto uploads = [&] {
            QStringList out;
            for (const QByteArray &line : fixtures::readFile(ui.dir.filePath("upload.commands")).split('\n'))
                if (const QJsonObject o = QJsonDocument::fromJson(line).object(); o.value("cmd").toString() == "upload")
                    out << o.value("post_album_id").toString() + ' '
                        + o.value("files").toArray().first().toObject().value("path").toString();
            return out;
        };
        const QStringList files{photo, inFolder, copied};
        QStringList want;
        for (int i = 0; i < ways.size(); ++i) {
            QVERIFY(openMenu("PARTY"));
            QVERIFY2(asks(ways[i]), qPrintable(ways[i] + ": " + ui.backend->errorMessage()));
            pressKey(ui.window, Qt::Key_Return);
            want << "PARTY " + files[i];
            QTRY_COMPARE(uploads(), want);
            QTRY_VERIFY(!dialog->property("visible").toBool());
        }

        // The album stops taking posts, then all of them do, each time with a menu open.
        QVERIFY(openMenu("PARTY"));
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE albums SET can_post = 0 WHERE album_id = 'PARTY';"));
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "albums_updated"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!albumMenuItems(ui).contains("addPhotos"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!albumMenu(ui)->property("visible").toBool());
        QVERIFY(openMenu("GAMES"));
        QCOMPARE(albumMenuItems(ui), ways);
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "shared_closed"));
        ui.backend->refreshNow();
        QTRY_COMPARE(albumMenuItems(ui), QStringList());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!albumMenu(ui)->property("visible").toBool());
        rightClick(ui.window, sharedRow(ui, "GAMES"));
        settle(ui.window);
        QVERIFY(!albumMenu(ui)->property("visible").toBool());
        QGuiApplication::clipboard()->clear();
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A title of any length leaves the question and its buttons inside the smallest window.
    void deleteAlbumQuestionFitsALongTitle() {
        for (const QString &title : {QString("Summer ").repeated(150), QString(1000, 'W')}) {
            UiHarness ui;
            openWithAlbums(ui, "delete-album-long");
            if (QTest::currentTestFailed())
                return;
            ui.window->resize(720, 480);
            QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
            settle(ui.window);
            QVERIFY(execCatalog(ui.dir.filePath("data"),
                                "UPDATE albums SET title = '" + title.toUtf8() + "' WHERE album_id = 'TRIP';"));
            QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "albums_updated"));
            ui.backend->refreshNow();
            QTRY_COMPARE(mapProperty(albumRow(ui, "TRIP"), "modelData").value("title").toString(), title);
            QVERIFY(askToDelete(ui, "TRIP"));
            QVERIFY(ui.snapshot(title.startsWith('W') ? "one-word" : "words"));
            const QRectF window(QPointF(0, 0), QSizeF(720, 480));
            auto *sheet = named(ui.root, "deleteAlbumSheet");
            QVERIFY(window.contains(sceneRect(sheet)));
            auto *text = named(ui.root, "deleteAlbumText"), *detail = named(ui.root, "deleteAlbumDetail");
            QVERIFY(text->property("truncated").toBool() && !detail->property("truncated").toBool());
            QVERIFY(text->property("contentWidth").toReal() <= text->width() + 0.5);
            QVERIFY(sceneRect(text).bottom() <= sceneRect(detail).top());
            for (const char *button : {"deleteAlbumConfirmButton", "deleteAlbumCancelButton"}) {
                QVERIFY2(sceneRect(sheet).contains(sceneRect(named(ui.root, button))), button);
                QVERIFY2(sceneRect(detail).bottom() <= sceneRect(named(ui.root, button)).top(), button);
            }
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    static QObject *renameAlbumDialog(const UiHarness &ui) { return ui.window->findChild<QObject *>("renameAlbumDialog"); }
    static QString rowTitle(const UiHarness &ui, const QString &albumId) {
        auto *row = albumRow(ui, albumId);
        return row ? mapProperty(row, "modelData").value("title").toString() : QString();
    }
    // Right-click, Rename Album…: whether the dialog is up, with the name selected in its field.
    static bool askToRename(const UiHarness &ui, const QString &albumId) {
        const QString title = rowTitle(ui, albumId);
        rightClick(ui.window, albumRow(ui, albumId));
        if (!QTest::qWaitFor([&] { return albumMenu(ui)->property("opened").toBool(); }))
            return false;
        settle(ui.window);
        click(ui.window, named(ui.root, "contextMenuItem_renameAlbum"));
        const bool asked = QTest::qWaitFor([&] {
            auto *field = named(ui.root, "renameAlbumName");
            return renameAlbumDialog(ui)->property("opened").toBool() && field && field->hasActiveFocus()
                && field->property("selectedText").toString() == title.left(255);
        });
        settle(ui.window);
        return asked;
    }

    void renameAlbumFromTheSidebar_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QSize>("size");
        QTest::newRow("dark-en") << "en" << false << QSize(1280, 800);
        QTest::newRow("light-ar-minimum") << "ar" << true << QSize(720, 480);
    }

    // #33: right-click, Rename Album…, and only a new name renames: that album, once.
    void renameAlbumFromTheSidebar() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, size);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        openWithAlbums(ui, "rename-album-" + QString::fromLatin1(QTest::currentDataTag()), language, true, {1280, 800}, light);
        if (QTest::currentTestFailed())
            return;
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        settle(ui.window);
        const auto closed = [&] {
            return QTest::qWaitFor([&] { return !renameAlbumDialog(ui)->property("visible").toBool(); });
        };
        QVERIFY(ui.window->property("renameAlbumSheet").value<QObject *>() == nullptr); // costs nothing until asked

        // Folders and Shared Albums have no menu.
        for (auto *row : {albumRow(ui, "FOLD"), named(ui.root, "sharedAlbum_0")}) {
            rightClick(ui.window, row);
            settle(ui.window);
            QVERIFY(!albumMenu(ui)->property("visible").toBool());
        }

        rightClick(ui.window, albumRow(ui, "TRIP"));
        QTRY_VERIFY(albumMenu(ui)->property("opened").toBool());
        settle(ui.window);
        QVERIFY(named(ui.root, "contextMenuItem_renameAlbum"));
        QVERIFY(ui.snapshot("menu"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!albumMenu(ui)->property("visible").toBool());

        // Nothing to rename to: the same name, none, or only spaces.
        QVERIFY(askToRename(ui, "TRIP"));
        QVERIFY(ui.snapshot("dialog"));
        auto *field = named(ui.root, "renameAlbumName");
        auto *confirm = named(ui.root, "renameAlbumConfirmButton");
        const auto refused = [&] {
            const bool enabled = confirm->isEnabled();
            pressKey(ui.window, Qt::Key_Return);
            settle(ui.window);
            return !enabled && renameAlbumDialog(ui)->property("opened").toBool() && !ui.backend->renamingAlbum();
        };
        QVERIFY(ui.window->property("dialogTyping").toBool());
        QVERIFY(refused());
        pressKey(ui.window, Qt::Key_Backspace);
        QCOMPARE(field->property("text").toString(), QString());
        QVERIFY(refused());
        typeText(ui.window, "  ");
        QVERIFY(refused());

        // A shortcut's letter is a letter here.
        const bool sidebar = ui.window->property("sidebarOpen").toBool();
        pressChar(ui.window, 's');
        QCOMPARE(field->property("text").toString(), QString("  s"));
        QCOMPARE(ui.window->property("sidebarOpen").toBool(), sidebar);
        QTRY_VERIFY(confirm->isEnabled());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(closed());
        QVERIFY(askToRename(ui, "TRIP")); // with the album's name again
        typeText(ui.window, "Nope");
        click(ui.window, named(ui.root, "renameAlbumCancelButton"));
        QVERIFY(closed());
        QTest::qWait(100);
        QVERIFY(albumWrites(ui).isEmpty());
        QCOMPARE(rowTitle(ui, "TRIP"), QString("Trip"));

        // From the row with the keyboard alone, and Escape goes back there.
        albumRow(ui, "TRIP")->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(albumMenu(ui)->property("opened").toBool());
        for (int i = 0; i < 8 && !named(ui.root, "contextMenuItem_renameAlbum")->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(renameAlbumDialog(ui)->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "renameAlbumName")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(closed());
        QTRY_VERIFY(albumRow(ui, "TRIP")->hasActiveFocus());

        // Return renames it, and the keys are the window's again.
        click(ui.window, albumRow(ui, "TRIP"));
        QTRY_COMPARE(ui.backend->activeAlbumId(), QString("TRIP"));
        QVERIFY(askToRename(ui, "TRIP"));
        typeText(ui.window, "Rome");
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(closed());
        QTRY_COMPARE(albumWrites(ui), QStringList{"album_rename TRIP Rome"});
        QTRY_COMPARE(rowTitle(ui, "TRIP"), QString("Rome"));
        QCOMPARE(ui.backend->activeAlbumTitle(), QString("Rome"));
        QTRY_VERIFY(!ui.backend->renamingAlbum());
        settle(ui.window);
        pressChar(ui.window, 's');
        QTRY_COMPARE(ui.window->property("sidebarOpen").toBool(), !sidebar);
        pressChar(ui.window, 's');
        QTRY_COMPARE(ui.window->property("sidebarOpen").toBool(), sidebar);
        settle(ui.window);

        // Two albums of one name are told apart. The Rename button does it too.
        QVERIFY(askToRename(ui, "INNER"));
        typeText(ui.window, "Tripod");
        click(ui.window, named(ui.root, "renameAlbumConfirmButton"));
        QVERIFY(closed());
        QTRY_COMPARE(rowTitle(ui, "INNER"), QString("Tripod"));
        QTRY_VERIFY(!ui.backend->renamingAlbum());
        settle(ui.window);
        QVERIFY(askToRename(ui, "INNER"));
        typeText(ui.window, "Nook");
        click(ui.window, named(ui.root, "renameAlbumConfirmButton"));
        QVERIFY(closed());
        QTRY_COMPARE(albumWrites(ui), (QStringList{"album_rename TRIP Rome", "album_rename INNER Tripod",
                                                   "album_rename INNER Nook"}));
        QTRY_COMPARE(rowTitle(ui, "INNER"), QString("Nook"));
        QCOMPARE(rowTitle(ui, "TRIPOD"), QString("Tripod"));
        QCOMPARE(ui.backend->activeAlbumId(), QString("TRIP"));
        QCOMPARE(ui.backend->errorMessage(), QString());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The album can go while its name is asked for, and so can the connection.
    void renameAlbumDialogEndsWithItsAlbumOrTheConnection() {
        UiHarness ui;
        openWithAlbums(ui, "rename-album-ends");
        if (QTest::currentTestFailed())
            return;
        const auto sync = [&](const char *mode) {
            QVERIFY(writeFile(ui.dir.filePath("upload.mode"), mode));
            ui.backend->refreshNow();
        };
        QVERIFY(askToRename(ui, "TRIP"));
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE albums SET is_deleted = 1 WHERE album_id = 'TRIPOD';"));
        sync("albums_updated");
        QTRY_VERIFY(!albumRow(ui, "TRIPOD"));
        QVERIFY(renameAlbumDialog(ui)->property("opened").toBool()); // another album's end is nothing to it
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE albums SET is_deleted = 1 WHERE album_id = 'TRIP';"));
        sync("albums_updated");
        QTRY_VERIFY(!renameAlbumDialog(ui)->property("visible").toBool());

        QVERIFY(askToRename(ui, "INNER"));
        sync("libraries_closed");
        QTRY_VERIFY(!renameAlbumDialog(ui)->property("visible").toBool());
        QVERIFY(!ui.backend->canAlbums());

        // While one is being renamed the menu offers neither that nor deleting.
        sync("albums_only");
        QTRY_VERIFY(ui.backend->canAlbums() && !ui.backend->canUpload());
        QVERIFY(albumWrites(ui).isEmpty());
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "rename_silent"));
        QVERIFY(askToRename(ui, "INNER"));
        typeText(ui.window, "Nook");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->renamingAlbum());
        QTRY_COMPARE(albumWrites(ui), QStringList{"album_rename INNER Nook"});
        QTRY_VERIFY(!renameAlbumDialog(ui)->property("visible").toBool());
        QCOMPARE(rowTitle(ui, "INNER"), QString("Nook")); // before iCloud answers
        rightClick(ui.window, albumRow(ui, "INNER"));
        settle(ui.window);
        for (const QVariant &item : albumMenu(ui)->property("normalizedItems").toList())
            QVERIFY(item.toMap().value("id") != "renameAlbum" && item.toMap().value("id") != "deleteAlbum");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A title of any length leaves the dialog and its buttons inside the smallest window.
    void renameAlbumDialogFitsALongTitle() {
        for (const QString &title : {QString("Summer ").repeated(60), QString(1000, 'W')}) {
            UiHarness ui;
            openWithAlbums(ui, "rename-album-long");
            if (QTest::currentTestFailed())
                return;
            ui.window->resize(720, 480);
            QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
            settle(ui.window);
            QVERIFY(execCatalog(ui.dir.filePath("data"),
                                "UPDATE albums SET title = '" + title.toUtf8() + "' WHERE album_id = 'TRIP';"));
            QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "albums_updated"));
            ui.backend->refreshNow();
            QTRY_COMPARE(rowTitle(ui, "TRIP"), title);
            QVERIFY(askToRename(ui, "TRIP"));
            QVERIFY(ui.snapshot(title.startsWith('W') ? "one-word" : "words"));
            const QRectF window(QPointF(0, 0), QSizeF(720, 480));
            auto *sheet = named(ui.root, "renameAlbumSheet");
            auto *field = named(ui.root, "renameAlbumName");
            auto *confirm = named(ui.root, "renameAlbumConfirmButton");
            QVERIFY(window.contains(sceneRect(sheet)));
            for (const char *name : {"renameAlbumName", "renameAlbumConfirmButton", "renameAlbumCancelButton"})
                QVERIFY2(sceneRect(sheet).contains(sceneRect(named(ui.root, name))), name);
            // The field holds 255 characters of it, which is no change.
            QCOMPARE(field->property("text").toString(), title.left(255));
            QVERIFY(!confirm->isEnabled());
            pressKey(ui.window, Qt::Key_Return);
            settle(ui.window);
            QVERIFY(renameAlbumDialog(ui)->property("opened").toBool());
            pressKey(ui.window, Qt::Key_Right);
            pressKey(ui.window, Qt::Key_Backspace);
            QTRY_VERIFY(confirm->isEnabled());
            QVERIFY(albumWrites(ui).isEmpty());
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    // Trip and Inner with sel-001 to sel-005, and in Trip with family three posts of the user's own, sh-0 to
    // sh-2, and two by someone else, sh-3 and sh-4. The user may delete photos too.
    static void openWithMembers(UiHarness &ui, const QString &name, const QString &language = "en",
                                const QSize &size = {1280, 800}, bool light = false) {
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "can_delete"));
        openWithAlbums(ui, name, language, true, {1280, 800}, light, 12,
            "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT 'icloud', album_id, asset_id FROM assets, albums"
            " WHERE album_id IN ('TRIP', 'INNER') AND asset_id BETWEEN 'sel-001' AND 'sel-005';"
            "INSERT INTO assets (source_id, asset_id, master_id, capture_epoch_ms, local_day)"
            " SELECT 'icloud_shared', 'sh-' || substr(asset_id, 7), asset_id, capture_epoch_ms, local_day FROM assets"
            " WHERE asset_id BETWEEN 'sel-000' AND 'sel-004';"
            "INSERT INTO album_assets (source_id, album_id, asset_id, can_remove)"
            " SELECT source_id, 'SH1', asset_id, asset_id < 'sh-3' FROM assets WHERE source_id = 'icloud_shared';");
        if (QTest::currentTestFailed())
            return;
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        QTRY_VERIFY(ui.backend->canDelete());
        QVERIFY(QFile::remove(ui.dir.filePath("upload.mode")));
    }
    static QStringList shownPhotos(const UiHarness &ui) {
        QStringList ids;
        for (int i = 0; i < ui.backend->totalCount(); ++i)
            ids << ui.backend->rowModel()->assetAt(i).value("assetId").toString();
        return ids;
    }
    static bool showsPhotos(const UiHarness &ui, const QStringList &ids) {
        const bool shows = QTest::qWaitFor([&] { return shownPhotos(ui) == ids; });
        if (!shows)
            qWarning() << "shown:" << shownPhotos(ui);
        settle(ui.window);
        return shows;
    }
    static void openMembers(const UiHarness &ui, const QString &album) {
        if (album == "SH1")
            ui.backend->openAlbum("icloud_shared", album);
        else
            ui.backend->openAlbum("icloud", album);
        QVERIFY(showsPhotos(ui, album == "SH1" ? QStringList{"sh-0", "sh-1", "sh-2", "sh-3", "sh-4"}
                                               : QStringList{"sel-001", "sel-002", "sel-003", "sel-004", "sel-005"}));
        QTRY_VERIFY(ui.visibleTile(album == "SH1" ? "icloud_shared|sh-0" : "icloud|sel-001"));
        settle(ui.window);
    }
    static bool popupIs(const UiHarness &ui, const char *name, const char *property, bool value) {
        const bool is = QTest::qWaitFor([&] { return ui.window->findChild<QObject *>(name)->property(property).toBool() == value; });
        settle(ui.window);
        return is;
    }
    // Right-click; the menu item of that name, if the menu has it.
    static QQuickItem *photoMenuItem(const UiHarness &ui, QQuickItem *target, const char *id) {
        rightClick(ui.window, target);
        if (!popupIs(ui, "contextMenu", "opened", true))
            return nullptr;
        auto *item = named(ui.root, QStringLiteral("contextMenuItem_") + id);
        return item && item->isVisible() ? item : nullptr;
    }
    static bool closeMenu(const UiHarness &ui) {
        pressKey(ui.window, Qt::Key_Escape);
        return popupIs(ui, "contextMenu", "visible", false);
    }
    static bool dialogHasFocusOn(const UiHarness &ui, const char *dialog, const char *button) {
        const bool open = QTest::qWaitFor([&] {
            auto *item = named(ui.root, button);
            return ui.window->findChild<QObject *>(dialog)->property("opened").toBool() && item && item->hasActiveFocus();
        });
        settle(ui.window);
        return open;
    }
    static QString textOf(const UiHarness &ui, const char *name) { return named(ui.root, name)->property("text").toString(); }
    // Whole, inside the dialog, clear of each other, and in the reading order.
    static void verifyDialogButtons(const UiHarness &ui, const char *dialogName, const QStringList &names) {
        auto *dialog = ui.window->findChild<QObject *>(dialogName);
        const QRectF area(dialog->property("x").toReal(), dialog->property("y").toReal(),
                          dialog->property("width").toReal(), dialog->property("height").toReal());
        QVERIFY(QRectF(QPointF(0, 0), ui.root->size()).contains(area));
        const bool rtl = ui.window->property("rightToLeft").toBool();
        QRectF last;
        for (const QString &name : names) {
            auto *button = named(ui.root, name);
            QVERIFY2(button && button->isVisible(), qPrintable(name));
            const QRectF rect = sceneRect(button);
            const QString where = QStringLiteral("%1 in %2: %3 of %4 wide").arg(name, ui.translator->language())
                                      .arg(rect.width()).arg(button->implicitWidth());
            QVERIFY2(area.contains(rect) && rect.width() >= button->implicitWidth() - 0.5, qPrintable(where));
            if (!last.isNull())
                QVERIFY2(rtl ? rect.right() <= last.left() : rect.left() >= last.right(), qPrintable(where));
            last = rect;
        }
    }

    void removePhotosFromAnAlbum_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QSize>("size");
        QTest::newRow("dark-en") << "en" << false << QSize(1280, 800);
        QTest::newRow("light-ar-minimum") << "ar" << true << QSize(720, 480);
    }

    // #33: Remove from Album from the grid, for a selection and in the viewer, and both ways to undo it.
    void removePhotosFromAnAlbum() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, size);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        openWithMembers(ui, "remove-" + QString::fromLatin1(QTest::currentDataTag()), language, size, light);
        if (QTest::currentTestFailed())
            return;
        const auto say = [](const char *text, int n = -1) { return QCoreApplication::translate("Main", text, nullptr, n); };
        const auto notice = [&](int n) {
            return QCoreApplication::translate("Backend", "Removed %Ln photos from “%1”.", nullptr, n).arg("Trip");
        };

        // In the library there is no album to remove from; the rest of the menu is there.
        for (const bool selection : {false, true}) {
            if (selection)
                click(ui.window, ui.visibleTile(tileName(1)), Qt::ControlModifier);
            QVERIFY(photoMenuItem(ui, ui.visibleTile(tileName(1)), "delete"));
            for (const char *id : {"removeFromAlbum", "removePost"})
                QVERIFY2(!named(ui.root, QStringLiteral("contextMenuItem_") + id), id);
            QVERIFY(closeMenu(ui));
        }
        ui.backend->clearSelection();

        openMembers(ui, "TRIP");
        QVERIFY(!photoMenuItem(ui, ui.visibleTile(tileName(2)), "removePost"));
        auto *item = named(ui.root, "contextMenuItem_removeFromAlbum");
        QVERIFY(item && item->isVisible() && named(ui.root, "contextMenuItem_delete"));
        QVERIFY(sceneRect(item).top() > sceneRect(named(ui.root, "contextMenuItem_addToAlbum")).top());
        QVERIFY(ui.snapshot("menu"));
        click(ui.window, item);
        QTRY_COMPARE(albumWrites(ui), QStringList{"album_remove TRIP sel-002"});
        QTRY_COMPARE(ui.backend->noticeMessage(), notice(1));
        QVERIFY(showsPhotos(ui, {"sel-001", "sel-003", "sel-004", "sel-005"}));
        const QColor want = QColor::fromHsv(27, 200, 200);
        ui.verifyTileRenderedColor(tileName(3), [&](const QColor &c) { return sameColor(c, want); }, want.name());
        QVERIFY(!ui.window->findChild<QObject *>("deleteDialog")->property("visible").toBool()); // it doesn't ask
        QVERIFY(ui.snapshot("removed"));
        auto *undo = named(ui.root, "undoRemovalButton"), *dismiss = named(ui.root, "toastDismissButton");
        QVERIFY(undo && undo->isVisible() && !sceneRect(undo).intersects(sceneRect(dismiss)));
        QVERIFY(ui.root->contains(sceneRect(undo).topLeft()) && ui.root->contains(sceneRect(dismiss).bottomRight()));
        click(ui.window, undo);
        QStringList writes{"album_remove TRIP sel-002", "album_add TRIP sel-002"};
        QTRY_COMPARE(albumWrites(ui), writes);
        QVERIFY(showsPhotos(ui, {"sel-001", "sel-002", "sel-003", "sel-004", "sel-005"}));

        // A selection, and Ctrl+Z from another view.
        for (int i : {2, 1})
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);
        QTRY_VERIFY(ui.backend->removalTarget().value("enabled").toBool());
        item = photoMenuItem(ui, ui.visibleTile(tileName(2)), "removeFromAlbum");
        QVERIFY(item && item->isEnabled());
        QCOMPARE(item->property("text").toString(), say("Remove %Ln Photos from Album", 2));
        QVERIFY(ui.snapshot("selection-menu"));
        click(ui.window, item);
        writes << "album_remove TRIP sel-001,sel-002";
        QTRY_COMPARE(albumWrites(ui), writes);
        QTRY_COMPARE(ui.backend->noticeMessage(), notice(2));
        QVERIFY(showsPhotos(ui, {"sel-003", "sel-004", "sel-005"}));
        QCOMPARE(ui.backend->selectedCount(), 0);
        ui.backend->setView("all");
        QTRY_COMPARE(ui.backend->totalCount(), 12);
        pressKey(ui.window, Qt::Key_Z, Qt::ControlModifier);
        writes << "album_add TRIP sel-001,sel-002";
        QTRY_COMPARE(albumWrites(ui), writes);
        pressKey(ui.window, Qt::Key_Z, Qt::ControlModifier); // once
        QTest::qWait(100);
        QCOMPARE(albumWrites(ui), writes);
        QTRY_VERIFY(ui.backend->albumPicker()->idle());

        // In the viewer: the next photo shows.
        openMembers(ui, "TRIP");
        ui.backend->openViewer(2);
        QTRY_VERIFY(ui.backend->viewerOpen());
        settle(ui.window);
        QTRY_VERIFY(ui.backend->removalTarget().value("enabled").toBool());
        item = photoMenuItem(ui, named(ui.root, "viewerCanvas"), "removeFromAlbum");
        QVERIFY(item);
        QCOMPARE(item->property("text").toString(), say("Remove from Album"));
        click(ui.window, item);
        writes << "album_remove TRIP sel-003";
        QTRY_COMPARE(albumWrites(ui), writes);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("sel-004"));
        QTRY_COMPARE(ui.backend->noticeMessage(), notice(1));
        QVERIFY(named(ui.root, "undoRemovalButton")->isVisible());
        QVERIFY(ui.snapshot("viewer"));
        click(ui.window, named(ui.root, "toastDismissButton"));
        pressKey(ui.window, Qt::Key_Z, Qt::ControlModifier); // the offer went with the notice
        QTest::qWait(100);
        QCOMPARE(albumWrites(ui), writes);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Del, the bin and Delete ask as anywhere, and in an album of the user's own also offer to only take the
    // photos out of it.
    void deleteInAnAlbumOffersToRemove() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        openWithMembers(ui, "remove-or-delete");
        if (QTest::currentTestFailed())
            return;
        const auto asks = [&] { return dialogHasFocusOn(ui, "deleteDialog", "deleteCancelButton"); };
        const auto closed = [&] { return popupIs(ui, "deleteDialog", "visible", false); };
        const auto remove = [&] { return named(ui.root, "deleteRemoveButton"); };
        const auto focusOn = [&](const char *id) {
            ui.backend->setFocusedIndex(ui.backend->rowModel()->indexForKey(QStringLiteral("icloud|") + id));
        };

        // The library, before and after an album: two buttons.
        focusOn("sel-001");
        pressKey(ui.window, Qt::Key_Delete);
        QVERIFY(asks());
        QVERIFY(!remove()->isVisible() && !named(ui.root, "deleteDialogKeeps")->isVisible());
        verifyDialogButtons(ui, "deleteDialog", {"deleteConfirmButton", "deleteCancelButton"});
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(closed());

        // Return right after it opens, and Escape, do nothing.
        openMembers(ui, "TRIP");
        focusOn("sel-002");
        for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Escape}) {
            pressKey(ui.window, key == Qt::Key_Return ? Qt::Key_Delete : Qt::Key_Backspace);
            QVERIFY(asks());
            verifyDialogButtons(ui, "deleteDialog", {"deleteConfirmButton", "deleteRemoveButton", "deleteCancelButton"});
            QCOMPARE(textOf(ui, "deleteDialogKeeps"), QString("Remove from Album keeps it in your library."));
            QVERIFY(named(ui.root, "deleteDialogKeeps")->isVisible());
            QVERIFY(ui.snapshot("dialog"));
            pressKey(ui.window, key);
            QVERIFY(closed());
        }
        QTest::qWait(100);
        QVERIFY(albumWrites(ui).isEmpty());

        // Remove takes the one it asked about, by keyboard.
        pressKey(ui.window, Qt::Key_Delete);
        QVERIFY(asks());
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY(remove()->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(closed());
        QStringList writes{"album_remove TRIP sel-002"};
        QTRY_COMPARE(albumWrites(ui), writes);
        QVERIFY(showsPhotos(ui, {"sel-001", "sel-003", "sel-004", "sel-005"}));
        QTRY_VERIFY(!ui.backend->albumRemoval()->removing());

        // Delete deletes.
        focusOn("sel-003");
        pressKey(ui.window, Qt::Key_Delete);
        QVERIFY(asks());
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QVERIFY(closed());
        writes << "delete_asset  sel-003";
        QTRY_COMPARE(albumWrites(ui), writes);
        QVERIFY(showsPhotos(ui, {"sel-001", "sel-004", "sel-005"}));

        // A selection, with the bin.
        for (int i : {5, 1})
            click(ui.window, ui.visibleTile(tileName(i)), Qt::ControlModifier);
        QTRY_VERIFY(ui.backend->deleteTarget().value("enabled").toBool());
        settle(ui.window);
        click(ui.window, named(ui.root, "selectionDeleteButton"));
        QVERIFY(asks());
        QCOMPARE(textOf(ui, "deleteDialogKeeps"), QString("Remove from Album keeps them in your library."));
        click(ui.window, remove());
        QVERIFY(closed());
        writes << "album_remove TRIP sel-001,sel-005";
        QTRY_COMPARE(albumWrites(ui), writes);
        QVERIFY(showsPhotos(ui, {"sel-004"}));

        // While albums can't be changed only deleting is left.
        focusOn("sel-004");
        QTRY_VERIFY(ui.backend->deleteTarget().value("enabled").toBool());
        pressKey(ui.window, Qt::Key_Delete);
        QVERIFY(asks());
        QVERIFY(remove()->isEnabled());
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "no_albums"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!remove()->isEnabled());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(closed());
        pressKey(ui.window, Qt::Key_Delete);
        QVERIFY(asks());
        QVERIFY(!remove()->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(closed());
        QVERIFY(!photoMenuItem(ui, ui.visibleTile(tileName(4)), "removeFromAlbum"));
        QVERIFY(closeMenu(ui));
        ui.backend->setView("all");
        QTRY_COMPARE(ui.backend->totalCount(), 11); // all but the deleted one
        QCOMPARE(albumWrites(ui), writes);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // One removal at a time, and nothing asks to delete what is on its way out.
    void removalInProgressDisablesTheOthers() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        openWithMembers(ui, "remove-busy");
        if (QTest::currentTestFailed())
            return;
        openMembers(ui, "TRIP");
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "remove_holds"));
        auto *item = photoMenuItem(ui, ui.visibleTile(tileName(2)), "removeFromAlbum");
        QVERIFY(item);
        click(ui.window, item);
        QTRY_COMPARE(albumWrites(ui).size(), 1);
        item = photoMenuItem(ui, ui.visibleTile(tileName(3)), "removeFromAlbum");
        QVERIFY(item && !item->isEnabled() && !named(ui.root, "contextMenuItem_delete")->isEnabled());
        QVERIFY(closeMenu(ui));
        pressKey(ui.window, Qt::Key_Delete);
        QTest::qWait(100);
        QVERIFY(!ui.window->findChild<QObject *>("deleteDialog")->property("visible").toBool());
        QCOMPARE(shownPhotos(ui).size(), 5);
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "remove_fails:refused"));
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->errorMessage(), QString("1 photo couldn’t be removed from “Trip”."));
        settle(ui.window);
        QVERIFY(!named(ui.root, "undoRemovalButton")->isVisible());
        QCOMPARE(shownPhotos(ui).size(), 5);
        item = photoMenuItem(ui, ui.visibleTile(tileName(3)), "removeFromAlbum");
        QVERIFY(item && item->isEnabled());
        QVERIFY(closeMenu(ui));
        QCOMPARE(albumWrites(ui), QStringList{"album_remove TRIP sel-002"});
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void removePostsAsksFirst_data() { removePhotosFromAnAlbum_data(); }

    // #669: in a Shared Album they go for everyone, so it asks, about the user's own posts only.
    void removePostsAsksFirst() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, size);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        openWithMembers(ui, "remove-posts-" + QString::fromLatin1(QTest::currentDataTag()), language, size, light);
        if (QTest::currentTestFailed())
            return;
        const auto question = [](int n) {
            return QCoreApplication::translate("RemovePostsSheet", "Remove %Ln photos from “%1” for everyone?", nullptr, n)
                .arg("Trip with family");
        };
        const auto asks = [&] { return dialogHasFocusOn(ui, "removePostsDialog", "removePostsCancelButton"); };
        const auto closed = [&] { return popupIs(ui, "removePostsDialog", "visible", false); };
        const auto tile = [&](int i) { return ui.visibleTile(QStringLiteral("icloud_shared|sh-%1").arg(i)); };
        const auto focusOn = [&](int i) {
            ui.backend->setFocusedIndex(ui.backend->rowModel()->indexForKey(QStringLiteral("icloud_shared|sh-%1").arg(i)));
        };
        QVERIFY(!ui.window->property("removePostsSheet").value<QObject *>()); // costs nothing until asked
        openMembers(ui, "SH1");

        // The menu: in the place of Delete, which posts don't have.
        auto *item = photoMenuItem(ui, tile(1), "removePost");
        QVERIFY(item && !named(ui.root, "contextMenuItem_removeFromAlbum") && !named(ui.root, "contextMenuItem_delete"));
        QCOMPARE(item->property("text").toString(), QCoreApplication::translate("Main", "Remove from Album…"));
        QCOMPARE(item->property("shortcutText").toString(), QString("Del"));
        QVERIFY(item->property("destructive").toBool());
        QVERIFY(ui.snapshot("menu"));
        click(ui.window, item);
        QVERIFY(asks());
        QCOMPARE(textOf(ui, "removePostsText"), question(1));
        QVERIFY(!named(ui.root, "removePostsLeftOut")->isVisible());
        verifyDialogButtons(ui, "removePostsDialog", {"removePostsConfirmButton", "removePostsCancelButton"});
        QVERIFY(ui.window->property("dialogTyping").toBool());
        QVERIFY(ui.snapshot("dialog"));
        // Return right after it opens, Escape and Cancel all leave them alone.
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(closed());
        for (const Qt::Key key : {Qt::Key_Delete, Qt::Key_Backspace}) {
            focusOn(1);
            pressKey(ui.window, key);
            QVERIFY(asks());
            if (key == Qt::Key_Delete)
                pressKey(ui.window, Qt::Key_Escape);
            else
                click(ui.window, named(ui.root, "removePostsCancelButton"));
            QVERIFY(closed());
            QVERIFY(!ui.backend->albumRemoval()->asking());
        }

        // Someone else's: a notice.
        focusOn(4);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_COMPARE(ui.backend->noticeMessage(),
                     QCoreApplication::translate("Backend", "You can only remove photos you posted."));
        QVERIFY(!ui.window->findChild<QObject *>("removePostsDialog")->property("visible").toBool());
        QVERIFY(albumWrites(ui).isEmpty());

        // Both kinds, with the bin: a double click on Remove is one removal.
        for (int i : {3, 2, 0}) // not all on screen in the smallest window
            ui.backend->toggleSelected(i);
        QTRY_COMPARE(ui.backend->removalTarget().value("count").toInt(), 3);
        settle(ui.window);
        click(ui.window, named(ui.root, "selectionDeleteButton"));
        QVERIFY(asks());
        QCOMPARE(textOf(ui, "removePostsText"), question(2));
        QVERIFY(named(ui.root, "removePostsLeftOut")->isVisible());
        QCOMPARE(textOf(ui, "removePostsLeftOut"),
                 QCoreApplication::translate("RemovePostsSheet", "%Ln photos were posted by someone else and stay.", nullptr, 1));
        verifyDialogButtons(ui, "removePostsDialog", {"removePostsConfirmButton", "removePostsCancelButton"});
        QVERIFY(ui.snapshot("some"));
        doubleClickSlowly(ui, centreOf(named(ui.root, "removePostsConfirmButton")));
        QVERIFY(closed());
        QTRY_COMPARE(albumWrites(ui), QStringList{"shared_album_remove SH1 sh-0,sh-2"});
        QVERIFY(showsPhotos(ui, {"sh-1", "sh-3", "sh-4"}));
        QTRY_COMPARE(ui.backend->noticeMessage(),
                     QCoreApplication::translate("Backend", "Removed %Ln photos from “%1”.", nullptr, 2).arg("Trip with family"));
        QVERIFY(!named(ui.root, "undoRemovalButton")->isVisible());

        // In the viewer, which moves on; and then the album goes while it asks.
        ui.backend->openViewer(0);
        QTRY_VERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Delete);
        QVERIFY(asks());
        click(ui.window, named(ui.root, "removePostsConfirmButton"));
        QVERIFY(closed());
        QTRY_COMPARE(albumWrites(ui).last(), QString("shared_album_remove SH1 sh-1"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("sh-3"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE album_assets SET can_remove = 1;"));
        focusOn(3);
        QTRY_VERIFY(ui.backend->removalTarget().value("enabled").toBool());
        pressKey(ui.window, Qt::Key_Delete);
        QVERIFY(asks());
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "shared_closed"));
        ui.backend->refreshNow();
        QVERIFY(closed());
        QVERIFY(!photoMenuItem(ui, ui.visibleTile("icloud_shared|sh-3"), "removePost"));
        QVERIFY(closeMenu(ui));
        QCOMPARE(albumWrites(ui).size(), 2);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Both questions at the smallest window, about an album with a long name, in every language.
    void removalQuestionsFitEveryLanguage() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        openWithMembers(ui, "remove-fits", "en", {720, 480});
        if (QTest::currentTestFailed())
            return;
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE albums SET title = '" + QByteArray(1000, 'W') + "' WHERE album_id = 'SH1';"));
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "albums_updated"));
        ui.backend->refreshNow();
        QTRY_VERIFY(ui.backend->sharedAlbums().first().toMap().value("title").toString().startsWith("WWW"));
        const QStringList catalogs = QDir(":/i18n").entryList({"*.json"});
        QVERIFY(catalogs.size() > 10);
        for (const QString &catalog : catalogs) {
            const QString language = QFileInfo(catalog).completeBaseName();
            QVERIFY(writeFile(ui.dir.filePath("language"), language.toUtf8()));
            QTRY_COMPARE(ui.translator->language(), language);
            ui.engine.retranslate(); // plain qsTr() texts keep the language they were loaded in
            openMembers(ui, "TRIP");
            ui.backend->selectAll();
            QTRY_VERIFY(ui.backend->deleteTarget().value("enabled").toBool());
            pressKey(ui.window, Qt::Key_Delete);
            QVERIFY(dialogHasFocusOn(ui, "deleteDialog", "deleteCancelButton"));
            QCOMPARE(textOf(ui, "deleteRemoveButton"), QCoreApplication::translate("DeletePhotoSheet", "Remove from Album"));
            verifyDialogButtons(ui, "deleteDialog", {"deleteConfirmButton", "deleteRemoveButton", "deleteCancelButton"});
            if (language == "de" || language == "ar")
                QVERIFY(ui.snapshot("delete-" + language));
            pressKey(ui.window, Qt::Key_Escape);
            QVERIFY(popupIs(ui, "deleteDialog", "visible", false));

            openMembers(ui, "SH1");
            ui.backend->selectAll();
            QTRY_VERIFY(ui.backend->removalTarget().value("enabled").toBool());
            pressKey(ui.window, Qt::Key_Delete);
            QVERIFY(dialogHasFocusOn(ui, "removePostsDialog", "removePostsCancelButton"));
            verifyDialogButtons(ui, "removePostsDialog", {"removePostsConfirmButton", "removePostsCancelButton"});
            QRectF above;
            for (const char *name : {"removePostsText", "removePostsDetail", "removePostsLeftOut", "removePostsConfirmButton"}) {
                auto *line = named(ui.root, name);
                QVERIFY2(line->isVisible() && line->property("contentWidth").toReal() <= line->width() + 0.5, name);
                QVERIFY2(above.isNull() || above.bottom() <= sceneRect(line).top(), name);
                above = sceneRect(line);
            }
            if (language == "de" || language == "ar")
                QVERIFY(ui.snapshot("posts-" + language));
            pressKey(ui.window, Qt::Key_Escape);
            QVERIFY(popupIs(ui, "removePostsDialog", "visible", false));
            if (QTest::currentTestFailed())
                return;
        }
        QVERIFY(albumWrites(ui).isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Nothing in a title may displace the photos or the buttons, at the smallest window.
    void albumProposalTitleCannotDisplaceTheButtons() {
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("album-proposal-title", "en", false, [](const QString &dataDir, const QString &) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            QVector<chitra::LightAsset> photos;
            for (int i = 0; i < 12; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QStringLiteral("p%1").arg(i);
                a.localDay = 20261115;
                a.captureEpochMs = 1794744000000LL - i * 1000;
                a.width = a.height = 96;
                photos.push_back(a);
            }
            return fixtures::seedAssets(db, "icloud", photos);
        }, script, true));
        ui.window->resize(720, 480);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        QTRY_VERIFY(ui.backend->canAlbums());
        auto *dialog = ui.window->findChild<QObject *>("albumProposalDialog");
        QStringList ids{"nope"};
        for (int i = 0; i < 12; ++i)
            ids << QStringLiteral("p%1").arg(i);
        // As wide as 255 characters get.
        ui.backend->albumProposal()->propose(QString(255, QChar(0x9F98)), ids, {}, [](const QString &) {});
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle(ui.window);
        const QRectF frame = sceneRect(qvariant_cast<QQuickItem *>(dialog->property("background")));
        QVERIFY(QRectF(0, 0, 720, 480).contains(frame));
        auto *title = named(ui.root, "albumProposalTitle");
        QVERIFY2(title->property("lineCount").toInt() <= 4, qPrintable(QString::number(title->property("lineCount").toInt())));
        QRectF above;
        for (const char *name : {"albumProposalTitle", "albumProposalText", "albumProposalPhotos", "albumProposalLeftOut",
                                 "albumProposalCreateButton"}) {
            const QRectF rect = sceneRect(named(ui.root, name));
            QVERIFY2(frame.contains(rect) && rect.height() > 10, name);
            QVERIFY2(above.isNull() || rect.top() >= above.bottom() - 0.5, name);
            above = rect;
        }
        QVERIFY(sceneRect(named(ui.root, "albumProposalPhotos")).height() >= 59);
        QVERIFY(ui.snapshot("open"));
        ui.backend->albumProposal()->cancel();
    }

    void uploadDropWithWritesOffSaysWhyAndSendsNothing() {
        UiHarness ui;
        ui.icloudWrites = false;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("upload-off", "en", false, {}, script, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QVERIFY(!named(ui.root, "importButton")->isVisible());
        const QString photo = ui.dir.filePath("a.png");
        QImage img(8, 8, QImage::Format_RGB32);
        img.fill(Qt::green);
        QVERIFY(img.save(photo));
        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(photo)});
        const QPointF middle(ui.window->width() / 2.0, ui.window->height() / 2.0);
        QDragEnterEvent enter(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &enter);
        QDropEvent drop(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &drop);
        auto *toast = named(ui.root, "noticeToast");
        QTRY_VERIFY(toast->isVisible());
        QVERIFY2(ui.backend->errorMessage().contains("Allow changes to iCloud"), qPrintable(ui.backend->errorMessage()));
        pressKey(ui.window, Qt::Key_V, Qt::ControlModifier);
        QTest::qWait(50);
        QVERIFY(!QFile::exists(ui.dir.filePath("upload.commands")));
        QCOMPARE(ui.backend->totalCount(), 0);
    }

    void favoriteSwitchOffHidesActionAndIgnoresShortcut() {
        UiHarness ui;
        ui.icloudWrites = false;
        const QString script = ui.dir.filePath("favorite.py");
        // "../tests" also resolves from build/: makepkg maps __FILE__ to a path that doesn't exist.
        QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("favorite-disabled", "en", false, seedInfoCatalog, script, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QVERIFY(!ui.backend->canFavorite());
        pressKey(ui.window, Qt::Key_Home);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *heart = named(ui.root, "viewerFavoriteButton");
        QVERIFY(heart);
        QVERIFY(!heart->isVisible());
        pressChar(ui.window, 'f');
        QVERIFY(!ui.backend->viewerAsset().value("isFavorite").toBool());
        QVERIFY(!QFile::exists(ui.dir.filePath("favorite.commands")));
    }

    void favoritePhotoAndVideoWriteAndRollback_data() {
        scrubberViewportAndReflow_data();
    }

    void favoritePhotoAndVideoWriteAndRollback() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto mode = [&](const char *value) { return writeFile(ui.dir.filePath("favorite.mode"), value); };
        auto seed = [](const QString &data, const QString &root) {
            if (!seedInfoCatalog(data, root)) return false;
            return execCatalog(data,
                "UPDATE masters SET item_type='video' WHERE master_id=(SELECT master_id FROM assets WHERE asset_id='info-1');");
        };
        QVERIFY(mode("hold"));
        QVERIFY(ui.init(QStringLiteral("workflow-favorite-%1-%2").arg(language, light ? "light" : "dark"),
                        language, light, seed, script, true));
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QTRY_VERIFY(ui.backend->canFavorite());
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        ui.verifyTileRenderedColor("icloud|info-0", [](QColor c) { return c.red() > 150 && c.green() < 100; }, "favorite photo identity");
        pressKey(ui.window, Qt::Key_Home);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-0"));
        auto *heart = named(ui.root, "viewerFavoriteButton");
        QTRY_VERIFY(inViewport(heart, ui.root));
        auto *accessible = QAccessible::queryAccessibleInterface(heart);
        QVERIFY(accessible);
        QVERIFY(!accessible->text(QAccessible::Name).isEmpty());
        QVERIFY(accessible->state().checkable);
        QVERIFY(!accessible->state().checked);
        QVERIFY(ui.snapshot("unhearted"));
        click(ui.window, heart);
        // Optimistic frame while the mocked network request is explicitly held.
        QTRY_VERIFY(ui.backend->favoriteTarget().value("pending").toBool());
        QVERIFY(ui.backend->viewerAsset().value("isFavorite").toBool());
        QVERIFY(heart->property("checked").toBool());
        QVERIFY(!heart->isEnabled());
        QVERIFY(!ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());
        QVERIFY(writeFile(ui.dir.filePath("favorite.release"), "release"));
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());
        QTRY_COMPARE(ui.backend->favoritesCount(), 1);
        QVERIFY(ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-0"));
        // The heart must actually render, centred in the button. A font glyph sat several
        // pixels high, and a larger one touched the top border.
        settle(ui.window);
        QSignalSpy heartFrame(ui.window, &QQuickWindow::frameSwapped);
        ui.window->update();
        QVERIFY(heartFrame.wait(1500));
        auto *heartBackground = qobject_cast<QQuickItem *>(heart->property("background").value<QObject *>());
        QVERIFY(heartBackground);
        const QImage heartPixels = grabScene(ui.window);
        const qreal dpr = heartPixels.devicePixelRatio();
        const QRectF scene = heartBackground->mapRectToScene(heartBackground->boundingRect());
        const QRect border = QRectF(scene.topLeft() * dpr, scene.size() * dpr).toAlignedRect();
        const QColor foreground = ui.theme->foreground();
        QRect ink;
        for (int y = border.top() + 1; y < border.bottom(); ++y) {
            for (int x = border.left() + 5; x < border.right() - 5; ++x) {
                const QColor pixel = heartPixels.pixelColor(x, y);
                if (qAbs(pixel.red() - foreground.red()) + qAbs(pixel.green() - foreground.green())
                    + qAbs(pixel.blue() - foreground.blue()) < 40) {
                    ink |= QRect(x, y, 1, 1);
                }
            }
        }
        QVERIFY2(ink.width() >= 10 * dpr && ink.height() >= 10 * dpr, "filled heart is missing or clipped");
        const QPointF off = (QRectF(ink).center() - QRectF(border).center()) / dpr;
        QVERIFY2(qAbs(off.x()) <= 1 && qAbs(off.y()) <= 1,
                 qPrintable(QStringLiteral("heart is %1,%2 px off centre").arg(off.x()).arg(off.y())));
        QVERIFY(ui.snapshot("hearted"));
        auto *backLabel = named(ui.root, "viewerBackLabel");
        QVERIFY(backLabel);
        QVERIFY2(!backLabel->property("truncated").toBool(), "back button is cut short with room to spare");
        const int index = ui.backend->rowModel()->indexForKey("icloud|info-0");
        QVERIFY(ui.backend->rowModel()->assetAt(index).value("isFavorite").toBool());

        // The native button accepts keyboard activation; Space must not close the viewer.
        QTRY_VERIFY(heart->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(!ui.backend->viewerAsset().value("isFavorite").toBool());
        QTRY_COMPARE(ui.backend->favoritesCount(), 0);
        QVERIFY(ui.backend->viewerOpen());
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());

        // Failure rolls back this photo, even if the viewer moves to a different one.
        QVERIFY(QFile::remove(ui.dir.filePath("favorite.release")));
        QVERIFY(mode("hold-fail"));
        pressChar(ui.window, 'f');
        QTRY_VERIFY(ui.backend->favoriteTarget().value("pending").toBool());
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-1"));
        QVERIFY(!ui.backend->viewerAsset().value("isFavorite").toBool());
        QVERIFY(writeFile(ui.dir.filePath("favorite.release"), "release"));
        QTRY_VERIFY(!ui.backend->errorMessage().isEmpty());
        QVERIFY(!ui.backend->viewerAsset().value("isFavorite").toBool());
        QVERIFY(!ui.backend->rowModel()->assetAt(index).value("isFavorite").toBool());
        pressKey(ui.window, Qt::Key_Left);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-0"));
        QVERIFY(!ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());
        ui.backend->clearNotice();
        QVERIFY(mode("success"));
        pressChar(ui.window, 'f');
        QTRY_COMPARE(ui.backend->favoritesCount(), 1);
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());

        // A video uses the same write path. No playback is needed to change its heart.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-1"));
        QVERIFY(ui.backend->viewerAsset().value("isVideo").toBool());
        pressChar(ui.window, 'f');
        QTRY_COMPARE(ui.backend->favoritesCount(), 2);
        QVERIFY(ui.backend->database()->getAsset("icloud", "info-1")->isFavorite());
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());
        // Every toolbar button stays inside the window at its minimum width, beside the sidebar.
        ui.window->resize(ui.window->minimumWidth(), 620);
        QTRY_COMPARE(ui.root->width(), qreal(ui.window->minimumWidth()));
        QVERIFY(ui.window->property("sidebarOpen").toBool());
        settle(ui.window);
        QRectF previous;
        for (const char *name : {"viewerBackButton", "viewerFavoriteButton", "viewerCopyButton",
                                 "viewerExportButton", "viewerInfoButton", "viewerMoreButton"}) {
            auto *button = named(ui.root, name);
            QVERIFY2(button && button->isVisible(), name);
            const QRectF rect = button->mapRectToScene(button->boundingRect());
            QVERIFY2(rect.left() >= 0 && rect.right() <= ui.root->width(),
                     qPrintable(QStringLiteral("%1 spans %2..%3 of %4").arg(QLatin1String(name))
                                    .arg(rect.left()).arg(rect.right()).arg(ui.root->width())));
            QVERIFY2(!rect.intersects(previous), name);
            previous = rect;
        }
        QVERIFY(ui.snapshot("video-narrow"));

        // Unhearting in Favorites removes exactly that asset after confirmation.
        ui.backend->closeViewer();
        ui.backend->setView("favorites");
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        ui.backend->setFocusedIndex(0);
        pressChar(ui.window, 'f');
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(0), QString("icloud|info-1"));
        QVERIFY(!ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());

        // Losing the sidecar rolls back an in-flight video write and hides write actions.
        QVERIFY(mode("crash"));
        pressChar(ui.window, 'f');
        QTRY_VERIFY(!ui.backend->canFavorite());
        QVERIFY(ui.backend->rowModel()->assetAt(0).value("isFavorite").toBool());
        QVERIFY(ui.backend->database()->getAsset("icloud", "info-1")->isFavorite());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A sort moves the sidebar's rows: every album keeps its row item and its decoded cover, and
    // only the names the rows go by follow the new order.
    void albumSortMovesRowsAndKeepsTheirCovers() {
        UiHarness ui;
        const QStringList ids{"delta", "alpha", "charlie", "bravo"};
        QVERIFY(ui.init("album-rows", "en", false, [&](const QString &data, const QString &root) {
            if (!seedMultiYearCatalog(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            for (int i = 0; i < ids.size(); ++i) {
                const QString cover = QStringLiteral("2026-%1-0").arg(12 - i, 2, 10, QLatin1Char('0'));
                if (!db.upsertAlbum({"icloud", ids[i], "PrimarySync", "album", ids[i], "", i, true, cover, 1})
                    || !db.replaceAlbumAssets("icloud", ids[i], {cover}))
                    return false;
            }
            return true;
        }));
        ui.backend->setAlbumSortOrder("custom");
        QTRY_COMPARE(ui.backend->userAlbums().size(), 4);
        const auto rowOf = [&](const QString &id) {
            auto *list = named(ui.root, "userAlbumsList");
            return findItem(list, [&](QQuickItem *i) { return mapProperty(i, "modelData").value("albumId") == id; });
        };
        const auto coverOf = [&](QQuickItem *row) {
            return findItem(row, [](QQuickItem *i) {
                return i->property("source").isValid() && i->property("status").isValid();
            });
        };
        QHash<QString, QQuickItem *> rows;
        QHash<QString, std::shared_ptr<QSignalSpy>> covers;
        for (const QString &id : ids) {
            rows[id] = rowOf(id);
            QVERIFY(rows[id]);
            QTRY_COMPARE(coverOf(rows[id])->property("status").toInt(), 1);
            covers[id] = std::make_shared<QSignalSpy>(coverOf(rows[id]), SIGNAL(statusChanged(QQuickImageBase::Status)));
            QVERIFY(covers[id]->isValid());
        }
        for (const QString &order : {QString("name_asc"), QString("name_desc"), QString("custom")}) {
            ui.backend->setAlbumSortOrder(order);
            settle(ui.window);
            QStringList expected = ids;
            if (order != "custom")
                std::sort(expected.begin(), expected.end());
            if (order == "name_desc")
                std::reverse(expected.begin(), expected.end());
            qreal y = -1;
            for (int i = 0; i < expected.size(); ++i) {
                QQuickItem *row = named(ui.root, "userAlbum_" + QString::number(i));
                QVERIFY(row);
                QCOMPARE(row, rows[expected[i]]);
                QVERIFY2(row->y() > y && row->height() == 34, qPrintable(order));
                y = row->y();
                QCOMPARE(covers[expected[i]]->count(), 0);
            }
        }
        // Resizing across the surfaceScale threshold (1440x900) must not reload any album cover.
        for (const QSize size : {QSize(2080, 1386), QSize(1120, 740)}) {
            ui.window->resize(size);
            QTRY_COMPARE(ui.root->size().toSize(), size);
            settle(ui.window);
            for (const QString &id : ids)
                QCOMPARE(covers[id]->count(), 0);
        }
        // The rows still open what they name.
        click(ui.window, named(ui.root, "userAlbum_1"));
        QTRY_COMPARE(ui.backend->activeAlbumId(), ids[1]);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void albumsSidebarFolderToggleAndAlbumFiltering() {
        UiHarness ui;
        QString kyotoImgPath;
        QString sharedImgPath;
        QVERIFY(ui.init("albums", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            const QString cacheDir = QDir(rootDir).filePath("cache");
            QDir().mkpath(cacheDir);
            kyotoImgPath = QDir(cacheDir).filePath("thumbs/ky/ot/kyoto.png");
            sharedImgPath = QDir(cacheDir).filePath("thumbs/sh/ar/shared.png");
            QDir().mkpath(QFileInfo(kyotoImgPath).absolutePath());
            QDir().mkpath(QFileInfo(sharedImgPath).absolutePath());
            if (!saveSolidPng(kyotoImgPath, QColor("#d9480f"), 120, 90))
                return false;
            if (!saveSolidPng(sharedImgPath, QColor("#2b8a3e"), 120, 90))
                return false;

            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0});

            auto mk = [](const QString &sid, const QString &aid, const QString &cs, int day, qint64 ts) {
                return checksumAsset(sid, aid, aid + ".jpg", cs, day, ts, {120, 90});
            };
            fixtures::seedAssets(db, "icloud", {
                mk("icloud", "all-only", "cs-all", 20260701, 1782864000000LL),
                mk("icloud", "kyoto-1", "cs-kyoto", 20260702, 1782950400000LL),
            });
            fixtures::seedAssets(db, "icloud_shared", {
                mk("icloud_shared", "hike-1", "cs-shared", 20260703, 1783036800000LL),
            });
            db.recordCacheEntry("cs-all", chitra::CacheTier::Thumb, "thumbs/ky/ot/kyoto.png", 1024, 1000);
            db.recordCacheEntry("cs-kyoto", chitra::CacheTier::Thumb, "thumbs/ky/ot/kyoto.png", 1024, 1000);
            db.recordCacheEntry("cs-shared", chitra::CacheTier::Thumb, "thumbs/sh/ar/shared.png", 1024, 1000);

            db.upsertAlbum({"icloud", "folder-travel", "PrimarySync", "folder", "Travel", "", 0, true, "", 0});
            db.upsertAlbum({"icloud", "alb-kyoto", "PrimarySync", "album", "Kyoto Trip", "folder-travel", 1, true, "kyoto-1", 1});
            db.replaceAlbumAssets("icloud", "alb-kyoto", {"kyoto-1"});
            db.upsertAlbum({"icloud_shared", "sh-hike", "SharedStream:sh-hike", "shared", "Weekend Hike", "", 0, true, "hike-1", 1});
            db.replaceAlbumAssets("icloud_shared", "sh-hike", {"hike-1"});
            return true;
        }));

        // All Photos shows only the 2 library items (never the shared album item)
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QCOMPARE(ui.backend->allCount(), 2);
        QTRY_VERIFY(inViewport(named(ui.root, "userAlbum_0"), ui.root));
        QTRY_VERIFY(inViewport(named(ui.root, "userAlbum_1"), ui.root));
        QTRY_VERIFY(inViewport(named(ui.root, "sharedAlbum_0"), ui.root));

        // #458: Tab goes from row to row, Return opens one, and the photos get the keyboard.
        auto *photos = named(ui.root, "gridArea");
        named(ui.root, "navAll")->forceActiveFocus(Qt::TabFocusReason);
        QStringList stops;
        for (int i = 0; i < 30 && !ui.window->activeFocusItem()->objectName().startsWith("sharedAlbum_"); ++i) {
            stops << ui.window->activeFocusItem()->objectName();
            pressKey(ui.window, Qt::Key_Tab);
        }
        stops << ui.window->activeFocusItem()->objectName();
        const QStringList rows{"navAll", "navFavorites", "navRecent", "navMap", "userAlbum_0", "userAlbum_1", "sharedAlbum_0"};
        QCOMPARE(stops.filter(QRegularExpression("^(nav|userAlbum|sharedAlbum)")), rows);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->activeAlbumId(), QString("sh-hike"));
        QVERIFY(photos->hasActiveFocus());
        named(ui.root, "userAlbum_1")->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->activeAlbumId(), QString("alb-kyoto"));
        QVERIFY(photos->hasActiveFocus());
        named(ui.root, "navFavorites")->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->activeView(), QString("favorites"));
        named(ui.root, "navMap")->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        named(ui.root, "navAll")->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        // A folder folds in place and keeps the keyboard.
        named(ui.root, "userAlbum_0")->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->userAlbums().size(), 1);
        QVERIFY(named(ui.root, "userAlbum_0")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->userAlbums().size(), 2);
        // An album's menu opens from its row, and Escape goes back there.
        auto *menu = ui.window->findChild<QObject *>("albumContextMenu");
        for (const auto &key : {QKeyCombination(Qt::Key_Menu), Qt::SHIFT | Qt::Key_F10}) {
            QTRY_VERIFY(named(ui.root, "userAlbum_1"));
            named(ui.root, "userAlbum_1")->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, key.key(), key.keyboardModifiers());
            QTRY_VERIFY(menu->property("opened").toBool());
            QCOMPARE(menu->property("albumId").toString(), QString("alb-kyoto"));
            QTRY_VERIFY(named(ui.root, "contextMenuItem_exportAlbum")->hasActiveFocus());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!menu->property("visible").toBool());
            QTRY_VERIFY(named(ui.root, "userAlbum_1")->hasActiveFocus());
        }
        // The focused row goes, here with its folder: the photos get the keyboard.
        ui.backend->toggleAlbumFolder("folder-travel");
        QTRY_VERIFY(photos->hasActiveFocus());
        ui.backend->toggleAlbumFolder("folder-travel");
        QTRY_COMPARE(ui.backend->userAlbums().size(), 2);
        settle(ui.window);

        // Click folder row -> collapses child album; click again -> expands
        click(ui.window, named(ui.root, "userAlbum_0"));
        QTRY_COMPARE(ui.backend->userAlbums().size(), 1);
        QTRY_VERIFY(inViewport(named(ui.root, "userAlbum_0"), ui.root));
        click(ui.window, named(ui.root, "userAlbum_0"));
        QTRY_COMPARE(ui.backend->userAlbums().size(), 2);

        // Click Kyoto Trip album in sidebar -> heading updates and only kyoto-1 is in grid
        QTRY_VERIFY(inViewport(named(ui.root, "userAlbum_1"), ui.root));
        click(ui.window, named(ui.root, "userAlbum_1"));
        QTRY_COMPARE(ui.backend->activeView(), QString("album"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Kyoto Trip"));
        QTRY_VERIFY(ui.visibleTile("icloud|kyoto-1") != nullptr);
        QVERIFY(ui.visibleTile("icloud|all-only") == nullptr);
        QVERIFY(ui.snapshot("album-kyoto"));

        // Click Shared Album -> switches to Weekend Hike and renders hike-1
        click(ui.window, named(ui.root, "sharedAlbum_0"));
        QTRY_COMPARE(ui.backend->activeAlbumTitle(), QString("Weekend Hike"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QTRY_VERIFY(ui.visibleTile("icloud_shared|hike-1") != nullptr);

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Album titles and filenames can come from other people (Shared Albums). Qt's default
    // text format renders HTML-looking strings and fetches their <img> over the network,
    // so anything from iCloud, a file or an error has to be plain text.
    void untrustedNamesStayPlainText() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            ++requests;
            while (QTcpSocket *socket = server.nextPendingConnection())
                socket->abort();
        });
        const auto hostile = [&](const QString &name) {
            return QStringLiteral("<img src=\"http://127.0.0.1:%1/%2.png\"><b>%2</b>").arg(server.serverPort()).arg(name);
        };

        UiHarness ui;
        QVERIFY(ui.init("untrusted-names", "en", false, [&](const QString &dataDir, const QString &) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0});
            chitra::LightAsset a;
            a.sourceId = "icloud_shared";
            a.assetId = "shared-1";
            a.filename = hostile("file") + ".jpg";
            a.localDay = 20260703;
            a.captureEpochMs = 1783036800000LL;
            a.width = 120;
            a.height = 90;
            fixtures::seedAssets(db, "icloud_shared", {a});
            db.upsertAlbum({"icloud", "mine", "PrimarySync", "album", hostile("mine"), "", 0, true, "", 0});
            db.upsertAlbum({"icloud_shared", "theirs", "SharedStream:theirs", "shared", hostile("theirs"), "", 0, true, "shared-1", 1});
            a.sourceId = "icloud";
            a.assetId = "own-1";
            a.filename = "own.jpg";
            fixtures::seedAssets(db, "icloud", {a});
            return db.replaceAlbumAssets("icloud_shared", "theirs", {"shared-1"})
                && execCatalog(dataDir, "UPDATE albums SET can_post = 1 WHERE album_id = 'theirs'; UPDATE album_assets SET can_remove = 1;");
        }, albumSidecar(ui), true));

        // Every Text on screen that shows a hostile name, and whether it is plain.
        QStringList shown;
        QStringList rich;
        const std::function<void(QQuickItem *)> visit = [&](QQuickItem *item) {
            if (item->inherits("QQuickText")) {
                const QString text = item->property("text").toString();
                if (text.contains(QLatin1String("<img"))) {
                    shown << text;
                    if (item->property("textFormat").toInt() != Qt::PlainText && !rich.contains(text))
                        rich << text;
                }
            }
            for (QQuickItem *child : item->childItems())
                visit(child);
        };
        const auto scan = [&] {
            shown.clear();
            visit(ui.root);
            return shown.join('\n');
        };

        QTRY_VERIFY(inViewport(named(ui.root, "sharedAlbum_0"), ui.root));
        QVERIFY(scan().contains("/mine.png"));
        // Add to Album: its row, and the name typed for a new one.
        QTRY_VERIFY(ui.backend->canAlbums() && ui.visibleTile("icloud|own-1"));
        click(ui.window, ui.visibleTile("icloud|own-1"));
        pressChar(ui.window, 'a');
        QTRY_VERIFY(named(ui.root, "albumPickerRow_0"));
        QTRY_COMPARE(scan().count("/mine.png"), 2); // sidebar and row
        named(ui.root, "albumPickerFilter")->setProperty("text", hostile("typed"));
        QTRY_VERIFY(scan().contains("/typed.png"));
        // Posting to theirs: the question's title, and the tooltip that says how far it is.
        named(ui.root, "albumPickerFilter")->setProperty("text", "theirs");
        QTRY_VERIFY(named(ui.root, "albumPickerRow_0"));
        settle(ui.window);
        click(ui.window, named(ui.root, "albumPickerRow_0"));
        QTRY_VERIFY(scan().contains("Post 1 Photo to “<img"));
        QVERIFY(writeFile(ui.dir.filePath("upload.mode"), "add_holds"));
        click(ui.window, named(ui.root, "albumPickerPostButton"));
        QTRY_VERIFY(ui.backend->albumPicker()->posting());
        auto *cloud = named(ui.root, "syncStatusButton");
        QTRY_VERIFY(!ui.window->findChild<QObject *>("albumPickerDialog")->property("visible").toBool());
        QTest::mouseMove(ui.window, cloud->mapToScene(QPointF(cloud->width() / 2, cloud->height() / 2)).toPoint());
        QTRY_VERIFY(ui.window->findChild<QObject *>("syncStatusTip")->property("opened").toBool());
        shown.clear();
        visit(ui.window->findChild<QObject *>("syncStatusTip")->property("contentItem").value<QQuickItem *>());
        QCOMPARE(shown.size(), 1);
        ui.backend->albumPicker()->stopPosting();
        QTRY_VERIFY(ui.backend->albumPicker()->idle());
        QVERIFY(QFile::remove(ui.dir.filePath("upload.mode")));
        // Delete Album: its question.
        QVERIFY(askToDelete(ui, "mine"));
        QTRY_COMPARE(scan().count("/mine.png"), 2); // sidebar and question
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!deleteAlbumDialog(ui)->property("visible").toBool());
        QVERIFY(!albumWrites(ui).join('\n').contains("album_delete")); // the post above is in it
        // Files dragged over theirs (#670): the hint under the drag, then the question the drop asks.
        QTRY_VERIFY(ui.backend->canPostFiles());
        {
            QQuickItem *row = named(ui.root, "sharedAlbum_0");
            QVERIFY(row);
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(sourcePath("fixtures/cc0/001-matterhorn-sunset.jpg"))});
            QDragEnterEvent enter(row->mapToScene(QPointF(row->width() / 2, row->height() / 2)), Qt::CopyAction, &mime,
                                  Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &enter);
            QQuickItem *newRow = nullptr;
            QTRY_VERIFY((newRow = named(ui.root, "newAlbumDropRow")) && newRow->isVisible()); // which moves the rows below it
            ui.window->grabWindow(); // lays the sidebar out
            const QPointF at = row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
            QDragMoveEvent move(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &move);
            QQuickItem *hint = nullptr;
            QTRY_VERIFY((hint = named(ui.root, "uploadDropHintLabel")));
            QTRY_VERIFY2(hint->property("text").toString().startsWith("Drop to post 1 item to “<img"),
                         qPrintable(hint->property("text").toString()));
            QCOMPARE(hint->property("textFormat").toInt(), int(Qt::PlainText));
            QVERIFY(scan().contains("Drop to post 1 item to “<img"));
            QDropEvent drop(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &drop);
        }
        QQuickItem *question = nullptr;
        QTRY_VERIFY2((question = named(ui.root, "uploadConfirmText")), qPrintable(ui.backend->errorMessage()));
        QTRY_VERIFY2(question->property("text").toString().startsWith("Post 1 file to “<img"),
                     qPrintable(question->property("text").toString() + " / " + ui.backend->errorMessage()));
        QCOMPARE(question->property("textFormat").toInt(), int(Qt::PlainText));
        QVERIFY(scan().contains("Post 1 file to “<img"));
        pressKey(ui.window, Qt::Key_Escape); // nothing is sent
        QTRY_VERIFY(!ui.window->findChild<QObject *>("uploadConfirmDialog")->property("visible").toBool());
        QVERIFY(albumWrites(ui).filter(QRegularExpression("^upload ")).isEmpty());
        click(ui.window, named(ui.root, "sharedAlbum_0"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QTRY_VERIFY(scan().count("/theirs.png") >= 2); // sidebar and heading
        // Remove from Album: its question.
        const int titles = scan().count("/theirs.png");
        QTRY_VERIFY(ui.backend->canSharedAlbums());
        ui.backend->setFocusedIndex(0);
        QTRY_VERIFY(ui.backend->removalTarget().value("enabled").toBool()); // its row is there: Del has something to act on
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(ui.window->findChild<QObject *>("removePostsDialog")->property("opened").toBool());
        QCOMPARE(scan().count("/theirs.png"), titles + 1);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.window->findChild<QObject *>("removePostsDialog")->property("visible").toBool());

        // Export dialog: hostile filename and hostile album title stay plain text.
        pressKey(ui.window, Qt::Key_S, Qt::ControlModifier);
        QTRY_VERIFY(ui.window->findChild<QObject *>("exportDialog")->property("opened").toBool());
        QTRY_VERIFY(scan().contains("/file.png"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.window->findChild<QObject *>("exportDialog")->property("visible").toBool());

        QTest::keyClick(ui.window, Qt::Key_I);
        QTRY_VERIFY(scan().contains("/file.png"));
        QTRY_VERIFY(scan().count("/theirs.png") >= 3); // and the photo's albums
        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_VERIFY(scan().count("/theirs.png") >= 4); // and the back button
        auto *statusLabel = named(ui.root, "viewerMediaStatusLabel");
        QVERIFY(statusLabel);
        QCOMPARE(statusLabel->property("textFormat").toInt(), int(Qt::PlainText));

        // How a search is read, and all of it in the tooltip where it doesn't fit.
        QTest::keyClick(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        pressChar(ui.window, '/');
        typeText(ui.window, hostile("typed").replace('"', '\'') + " and a good many more words than there is room for in the bar");
        QTRY_VERIFY(scan().contains("/typed.png"));
        settle(ui.window);
        auto *line = named(ui.root, "searchReading");
        QVERIFY(line->width() > 60); // the long title gave way to it
        QTest::mouseMove(ui.window, line->mapToScene(QPointF(line->width() / 2, line->height() / 2)).toPoint());
        QObject *tip = nullptr;
        QTRY_VERIFY((tip = ui.window->findChild<QObject *>("searchReadingTip")) && tip->property("opened").toBool());
        shown.clear();
        visit(tip->property("contentItem").value<QQuickItem *>());
        QCOMPARE(shown.size(), 1);

        QTest::qWait(200); // long enough for a stray image request to reach the server
        QVERIFY2(rich.isEmpty(), qPrintable("rendered as HTML:\n" + rich.join('\n')));
        QCOMPARE(requests, 0);
    }

    void albumsSortDropdownAndCoverThumbRefresh_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        QTest::newRow("light-da") << QString("da") << true;
        QTest::newRow("light-ar-rtl") << QString("ar") << true;
    }

    void albumsSortDropdownAndCoverThumbRefresh() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        QString lateCoverPath;
        QString dbPath;
        QVERIFY(ui.init("albums-sort-" + language, language, light, [&](const QString &dataDir, const QString &rootDir) {
            const QString cacheDir = QDir(rootDir).filePath("cache");
            QDir().mkpath(cacheDir);
            const QString img1 = QDir(cacheDir).filePath("thumbs/a1/00/a1.png");
            const QString img2 = QDir(cacheDir).filePath("thumbs/a2/00/a2.png");
            lateCoverPath = QDir(cacheDir).filePath("thumbs/sh/00/late.png");
            QDir().mkpath(QFileInfo(img1).absolutePath());
            QDir().mkpath(QFileInfo(img2).absolutePath());
            QDir().mkpath(QFileInfo(lateCoverPath).absolutePath());
            if (!saveSolidPng(img1, QColor("#d9480f"), 80, 80)
                || !saveSolidPng(img2, QColor("#1971c2"), 80, 80)) {
                return false;
            }
            // A corrupt cached cover decodes to a Ready placeholder. A repaired
            // download must replace those pixels even though Image.status is Ready.
            if (!writeFile(lateCoverPath, "corrupt thumbnail"))
                return false;

            dbPath = QDir(dataDir).filePath("catalog.db");
            chitra::CatalogDb db(dbPath);
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0});

            auto mk = [](const QString &sid, const QString &aid, const QString &cs, int day, qint64 ts) {
                return checksumAsset(sid, aid, aid + ".jpg", cs, day, ts, {80, 80});
            };
            fixtures::seedAssets(db, "icloud", {
                mk("icloud", "u-old1", "cs-a1", 20240101, 1704067200000LL),
                mk("icloud", "u-old2", "cs-a1", 20240102, 1704153600000LL),
                mk("icloud", "u-new1", "cs-a2", 20261110, 1794268800000LL),
            });
            fixtures::seedAssets(db, "icloud_shared", {
                mk("icloud_shared", "s-old1", "cs-a1", 20240201, 1706745600000LL),
                mk("icloud_shared", "s-old2", "cs-a1", 20240202, 1706832000000LL),
                mk("icloud_shared", "s-new1", "cs-late", 20261205, 1796428800000LL),
            });
            db.recordCacheEntry("cs-a1", chitra::CacheTier::Thumb, "thumbs/a1/00/a1.png", 512, 1000);
            db.recordCacheEntry("cs-a2", chitra::CacheTier::Thumb, "thumbs/a2/00/a2.png", 512, 1000);
            db.recordCacheEntry("cs-late", chitra::CacheTier::Thumb, "thumbs/sh/00/late.png", 17, 1000);

            // "Zebra Big" (older, 2 photos) vs "Alpha Fresh" (newer, 1 photo)
            db.upsertAlbum({"icloud", "alb-zebra", "PrimarySync", "album", "Zebra Big", "", 0, true, "u-old2", 2});
            db.replaceAlbumAssets("icloud", "alb-zebra", {"u-old1", "u-old2"});
            db.upsertAlbum({"icloud", "alb-alpha", "PrimarySync", "album", "Alpha Fresh", "", 1, true, "u-new1", 1});
            db.replaceAlbumAssets("icloud", "alb-alpha", {"u-new1"});

            // Shared: "Old Crowd" (2 photos) vs "Latest Shared" (1 photo, cover arrives late)
            db.upsertAlbum({"icloud_shared", "sh-crowd", "SharedStream:sh-crowd", "shared", "Old Crowd", "", 0, true, "s-old2", 2});
            db.replaceAlbumAssets("icloud_shared", "sh-crowd", {"s-old1", "s-old2"});
            db.upsertAlbum({"icloud_shared", "sh-latest", "SharedStream:sh-latest", "shared", "Latest Shared", "", 1, true, "s-new1", 1});
            db.replaceAlbumAssets("icloud_shared", "sh-latest", {"s-new1"});
            return true;
        }));

        // Default sort is "recent" -> newest album is at index 0 in both sections
        auto *sortCombo = named(ui.root, "albumSortCombo");
        QVERIFY(sortCombo != nullptr);
        auto *popup = sortCombo->property("popup").value<QObject *>();
        QVERIFY(popup != nullptr);
        QTRY_VERIFY(inViewport(sortCombo, ui.root));
        QCOMPARE(ui.backend->albumSortOrder(), QString("recent"));
        QTRY_COMPARE(ui.backend->userAlbums().at(0).toMap().value("albumId").toString(), QString("alb-alpha"));
        QTRY_COMPARE(ui.backend->sharedAlbums().at(0).toMap().value("albumId").toString(), QString("sh-latest"));

        auto coverImage = [&](const QString &rowName) {
            return findItem(named(ui.root, rowName), [](QQuickItem *i) {
                return i->property("source").isValid() && i->property("status").isValid();
            });
        };
        QTRY_VERIFY(coverImage("sharedAlbum_0") != nullptr);
        QTRY_COMPARE(coverImage("sharedAlbum_0")->property("status").toInt(), 1);

        // Every entry orders both lists as it says; each step changes what comes first.
        const struct { const char *key; const char *user; const char *shared; } orders[] = {
            {"count", "alb-zebra", "sh-crowd"},    {"name_asc", "alb-alpha", "sh-latest"},
            {"name_desc", "alb-zebra", "sh-crowd"}, {"recent", "alb-alpha", "sh-latest"},
            {"custom", "alb-zebra", "sh-crowd"},    {"recent", "alb-alpha", "sh-latest"},
        };
        for (const auto &order : orders) {
            click(ui.window, sortCombo);
            QTRY_VERIFY2(popup->property("opened").toBool(), order.key);
            const QString option = QStringLiteral("albumSortOption_") + QLatin1String(order.key);
            QTRY_VERIFY2(named(ui.root, option) && named(ui.root, option)->isVisible(), order.key);
            click(ui.window, named(ui.root, option));
            QTRY_VERIFY2(!popup->property("visible").toBool(), order.key);
            QCOMPARE(ui.backend->albumSortOrder(), QLatin1String(order.key));
            QTRY_COMPARE(mapProperty(named(ui.root, "userAlbum_0"), "modelData").value("albumId").toString(),
                         QLatin1String(order.user));
            QTRY_COMPARE(mapProperty(named(ui.root, "sharedAlbum_0"), "modelData").value("albumId").toString(),
                         QLatin1String(order.shared));
        }
        // The opener toggles; Escape and a click elsewhere close it, changing nothing.
        for (const char *route : {"opener", "escape", "outside"}) {
            click(ui.window, sortCombo);
            QTRY_VERIFY2(popup->property("opened").toBool(), route);
            if (qstrcmp(route, "opener") == 0)
                click(ui.window, sortCombo);
            else if (qstrcmp(route, "escape") == 0)
                pressKey(ui.window, Qt::Key_Escape);
            else
                QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier,
                                  QPoint(ui.window->width() - 8, ui.window->height() - 8));
            QTRY_VERIFY2(!popup->property("visible").toBool(), route);
            settle(ui.window);
            QVERIFY2(!popup->property("visible").toBool(), route);
            QCOMPARE(ui.backend->albumSortOrder(), QString("recent"));
        }

        // Click the sort ComboBox via real window mouse input and choose "Most Photos"
        click(ui.window, sortCombo);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "albumSortOption_count") != nullptr
                    && named(ui.root, "albumSortOption_count")->isVisible());
        auto *optionAccessible = QAccessible::queryAccessibleInterface(named(ui.root, "albumSortOption_count"));
        QVERIFY(optionAccessible != nullptr);
        QVERIFY(!optionAccessible->text(QAccessible::Name).isEmpty());
        click(ui.window, named(ui.root, "albumSortOption_count"));
        QTRY_VERIFY(!popup->property("visible").toBool());
        QTRY_COMPARE(ui.backend->albumSortOrder(), QString("count"));
        QTRY_COMPARE(ui.backend->userAlbums().at(0).toMap().value("albumId").toString(), QString("alb-zebra"));
        QTRY_COMPARE(ui.backend->sharedAlbums().at(0).toMap().value("albumId").toString(), QString("sh-crowd"));

        // Switch back to "Last Updated" via dropdown
        click(ui.window, sortCombo);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "albumSortOption_recent") != nullptr
                    && named(ui.root, "albumSortOption_recent")->isVisible());
        click(ui.window, named(ui.root, "albumSortOption_recent"));
        QTRY_VERIFY(!popup->property("visible").toBool());
        QTRY_COMPARE(ui.backend->albumSortOrder(), QString("recent"));
        QTRY_COMPARE(ui.backend->sharedAlbums().at(0).toMap().value("albumId").toString(), QString("sh-latest"));
        QTRY_COMPARE(mapProperty(named(ui.root, "sharedAlbum_0"), "modelData").value("albumId").toString(), QString("sh-latest"));
        QTRY_VERIFY(coverImage("sharedAlbum_0") != nullptr);
        QTRY_COMPARE(coverImage("sharedAlbum_0")->property("status").toInt(), 1);

        // Now deliver the late cover thumbnail for "Latest Shared" (sh-latest -> icloud_shared|s-new1)
        // and verify actual green pixels replace the corrupt cover placeholder.
        QVERIFY(saveSolidPng(lateCoverPath, QColor("#2f9e44"), 80, 80));
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.recordCacheEntry("cs-late", chitra::CacheTier::Thumb, "thumbs/sh/00/late.png", 512, 2000));
        }
        emit ui.backend->assetThumbReady(QStringLiteral("icloud_shared|s-new1"));

        auto *sharedRow0 = named(ui.root, "sharedAlbum_0");
        QVERIFY(sharedRow0 != nullptr);
        auto *image = coverImage("sharedAlbum_0");
        QVERIFY(image != nullptr);
        auto coverPixel = [&] {
            const QImage frame = grabScene(ui.window);
            const QPoint sample = (image->mapToScene(QPointF(image->width() / 2, image->height() / 2))
                                   * frame.devicePixelRatio()).toPoint();
            return frame.rect().contains(sample) ? frame.pixelColor(sample) : QColor();
        };
        QTRY_COMPARE(coverPixel(), QColor("#2f9e44"));

        // Keyboard input must select a sort option without triggering grid shortcuts.
        click(ui.window, sortCombo);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTest::keyClick(ui.window, Qt::Key_Home);
        QTest::keyClick(ui.window, Qt::Key_Down);
        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!popup->property("visible").toBool());
        QTRY_COMPARE(ui.backend->albumSortOrder(), QString("count"));
        QTRY_COMPARE(mapProperty(named(ui.root, "userAlbum_0"), "modelData").value("albumId").toString(), QString("alb-zebra"));
        QTRY_COMPARE(mapProperty(named(ui.root, "sharedAlbum_0"), "modelData").value("albumId").toString(), QString("sh-crowd"));
        // Reached with Tab, Space and Return open the dropdown, not the focused photo.
        for (const Qt::Key open : {Qt::Key_Space, Qt::Key_Return}) {
            sortCombo->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, open);
            QTRY_VERIFY(popup->property("opened").toBool());
            QVERIFY(!ui.backend->viewerOpen());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!popup->property("visible").toBool());
        }
        if (isOffscreenPlatform()) {
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->resize(QSize(760, 680));
            ui.window->update();
            QVERIFY(rendered.wait(2000));
            QTRY_COMPARE(ui.root->width(), qreal(760));
        }
        QTRY_VERIFY(inViewport(sortCombo, ui.root));
        click(ui.window, sortCombo);
        QTRY_VERIFY(named(ui.root, "albumSortOption_count") != nullptr
                    && inViewport(named(ui.root, "albumSortOption_count"), ui.root));
        QTRY_VERIFY(popup->property("opened").toBool());
        QSignalSpy popupRendered(ui.window, &QQuickWindow::frameSwapped);
        ui.window->update();
        QVERIFY(popupRendered.wait(2000));
        QVERIFY(ui.snapshot("albums-sorted-sidebar"));
        QTest::keyClick(ui.window, Qt::Key_Escape);

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #22: the library switcher on the sidebar's Library heading, by mouse and keyboard. What it
    // shows is checked on the tiles; the header names the library while it isn't both.
    void librarySwitcherFiltersTheGrid_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("en-dark") << "en" << false;
        QTest::newRow("ar-light") << "ar" << true;
    }
    void librarySwitcherFiltersTheGrid() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const auto seed = [](bool withShared) {
            return [withShared](const QString &dataDir, const QString &rootDir) {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open())
                    return false;
                QVector<chitra::LightAsset> assets;
                QHash<QString, QString> files;
                for (int i = 0; i < 4; ++i) {
                    chitra::LightAsset a;
                    a.sourceId = "icloud";
                    const bool shared = withShared && i % 2;
                    a.assetId = QStringLiteral("%1-%2").arg(shared ? "shared" : "mine").arg(i);
                    a.zoneName = shared ? "SharedSync-1" : "PrimarySync";
                    a.filename = a.assetId + ".jpg";
                    a.localDay = 20261101; // one day, so every tile is on screen
                    a.captureEpochMs = 1793491200000LL + i * 60000LL;
                    a.width = a.height = 80;
                    a.thumbChecksum = a.originalChecksum = "cs-" + a.assetId;
                    files[a.assetId] = QDir(rootDir).filePath(a.assetId + ".png");
                    if (!saveSolidPng(files[a.assetId], QColor(shared ? "#d9480f" : "#1971c2"), 80, 80))
                        return false;
                    assets << a;
                }
                return fixtures::seedAssets(db, "icloud", assets, files)
                    && db.upsertAlbum({"icloud", "alb", "PrimarySync", "album", "Mine", "", 0, true, "mine-0", 1})
                    && db.replaceAlbumAssets("icloud", "alb", {"mine-0"});
            };
        };
        QVERIFY(ui.init("library-switcher-" + language, language, light, seed(true)));
        auto *grid = named(ui.root, "gridArea");
        auto *label = named(ui.root, "viewLibraryLabel");
        QTRY_VERIFY(named(ui.root, "librarySwitcher"));
        auto *combo = named(ui.root, "librarySwitcher");
        auto *popup = combo->property("popup").value<QObject *>();
        QVERIFY(grid && label && popup);
        QTRY_VERIFY(inViewport(combo, ui.root));
        QVERIFY(!label->isVisible());
        QTRY_VERIFY(ui.visibleTile("icloud|mine-0") && ui.visibleTile("icloud|shared-1"));
        auto *accessible = QAccessible::queryAccessibleInterface(combo);
        QVERIFY(accessible && !accessible->text(QAccessible::Name).isEmpty());

        // Mouse: each entry does what it says.
        const auto choose = [&](const char *key) {
            click(ui.window, combo);
            QTRY_VERIFY(popup->property("opened").toBool());
            QTRY_VERIFY(named(ui.root, QString("library_") + key) && named(ui.root, QString("library_") + key)->isVisible());
            click(ui.window, named(ui.root, QString("library_") + key));
            QTRY_VERIFY(!popup->property("visible").toBool());
            QCOMPARE(ui.backend->library(), QString(key));
        };
        choose("shared");
        QTRY_VERIFY(!ui.visibleTile("icloud|mine-0") && ui.visibleTile("icloud|shared-1") && ui.visibleTile("icloud|shared-3"));
        QTRY_VERIFY(label->isVisible() && inViewport(label, ui.root));
        QCOMPARE(label->property("text").toString(), combo->property("displayText").toString());
        QVERIFY(label->property("implicitWidth").toReal() <= label->width() + 0.5);
        QVERIFY(ui.snapshot("shared"));
        choose("personal");
        QTRY_VERIFY(ui.visibleTile("icloud|mine-0") && ui.visibleTile("icloud|mine-2") && !ui.visibleTile("icloud|shared-1"));

        // The keys belong to the photos again: Return opens the focused one, not the dropdown.
        QTRY_VERIFY(grid->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QVERIFY(!popup->property("visible").toBool());
        ui.backend->closeViewer();
        QTRY_VERIFY(grid->isVisible());

        // Keyboard: Tab focus opens it with Space or Return, arrows and Return choose, Esc leaves it.
        for (const Qt::Key open : {Qt::Key_Space, Qt::Key_Return}) {
            combo->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, open);
            QTRY_VERIFY(popup->property("opened").toBool());
            QVERIFY(!ui.backend->viewerOpen());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!popup->property("visible").toBool());
            QCOMPARE(ui.backend->library(), QString("personal"));
        }
        combo->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(popup->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->library(), QString("shared"));
        QTRY_VERIFY(!popup->property("visible").toBool()); // and the same Return doesn't open it again
        QTRY_VERIFY(grid->hasActiveFocus());

        // An album with nothing in this library offers the way back.
        ui.backend->openAlbum("icloud", "alb");
        auto *both = named(ui.root, "emptyShowBothButton");
        QTRY_VERIFY(both && both->isVisible());
        QVERIFY(ui.snapshot("empty"));
        click(ui.window, both);
        QTRY_COMPARE(ui.backend->library(), QString("both"));
        QTRY_VERIFY(ui.visibleTile("icloud|mine-0"));
        QVERIFY(!both->isVisible() && !label->isVisible());

        // Shift+L goes round, with the sidebar closed too.
        ui.backend->setView("all");
        QVERIFY(QMetaObject::invokeMethod(ui.window, "focusVisibleContent"));
        ui.window->setProperty("sidebarOpen", false);
        for (const char *key : {"personal", "shared", "both"}) {
            pressKey(ui.window, Qt::Key_L, Qt::ShiftModifier);
            QTRY_COMPARE(ui.backend->library(), QString(key));
            QTRY_COMPARE(label->isVisible(), key != std::string_view("both"));
            QTRY_COMPARE(ui.visibleTile("icloud|mine-0") != nullptr, key != std::string_view("shared"));
            QTRY_COMPARE(ui.visibleTile("icloud|shared-1") != nullptr, key != std::string_view("personal"));
        }
        QVERIFY(ui.backend->noticeMessage().isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));

        // Without a Shared Library there is no control and no shortcut.
        UiHarness plain;
        QVERIFY(plain.init("library-switcher-none-" + language, language, light, seed(false)));
        QTRY_VERIFY(plain.visibleTile("icloud|mine-0"));
        QVERIFY(!named(plain.root, "librarySwitcher"));
        pressKey(plain.window, Qt::Key_L, Qt::ShiftModifier);
        QCOMPARE(plain.backend->library(), QString("both"));
        QVERIFY2(plain.warnings.isEmpty(), qPrintable(plain.warnings.join('\n')));
    }

    void contextMenuInGalleryAndViewer_data() {
        scrubberViewportAndReflow_data();
    }

    void contextMenuInGalleryAndViewer() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        auto seed = [](const QString &data, const QString &root) {
            if (!seedInfoCatalog(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            QImage red(1600, 1200, QImage::Format_RGB32);
            red.fill(QColor("#d04040"));
            QByteArray jpeg;
            QBuffer buf(&jpeg);
            buf.open(QIODevice::WriteOnly);
            if (!red.save(&buf, "JPEG"))
                return false;
            return !cache.storeBytes("icloud|info-0", chitra::CacheTier::Display, "jpg", jpeg).isEmpty()
                && !cache.storeBytes("icloud|info-0", chitra::CacheTier::Original, "jpg", jpeg).isEmpty();
        };
        QVERIFY(ui.init(QStringLiteral("workflow-context-menu-%1-%2").arg(language, light ? "light" : "dark"),
                        language, light, seed, script, true));
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QTRY_VERIFY(ui.backend->canFavorite());
        QTRY_COMPARE(ui.backend->totalCount(), 3);

        auto menuPopup = [&]() -> QObject * { return ui.window->findChild<QObject *>("contextMenu"); };
        auto checkMenuInWindow = [&](const char *where) {
            auto *popup = menuPopup();
            QVERIFY2(popup != nullptr, where);
            auto *content = popup->property("contentItem").value<QQuickItem *>();
            QVERIFY2(content != nullptr, where);
            settle(ui.window);
            const QRectF rect = content->mapRectToScene(content->boundingRect());
            QVERIFY2(rect.width() >= 160 && rect.height() >= 32, where);
            QVERIFY2(rect.left() >= 0 && rect.top() >= 0
                         && rect.right() <= ui.root->width() && rect.bottom() <= ui.root->height(),
                     qPrintable(QStringLiteral("%1: menu rect %2,%3..%4,%5 outside %6x%7")
                                    .arg(QLatin1String(where)).arg(rect.left()).arg(rect.top())
                                    .arg(rect.right()).arg(rect.bottom())
                                    .arg(ui.root->width()).arg(ui.root->height())));
        };

        // 1. Right-click unselected tile 1 in gallery -> focuses tile 1, opens menu with Get Info + Favorite.
        auto waitTile = [&](const QString &key) -> QQuickItem * {
            settle(ui.window);
            QQuickItem *found = nullptr;
            (void)QTest::qWaitFor([&]() {
                found = ui.visibleTile(key);
                return found != nullptr && found->isVisible() && found->width() > 0 && found->height() > 0;
            }, 3000);
            settle(ui.window);
            return ui.visibleTile(key);
        };
        QQuickItem *tile1 = waitTile("icloud|info-1");
        QVERIFY(tile1);

        rightClick(ui.window, tile1);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        QCOMPARE(ui.backend->focusedIndex(), 1);
        checkMenuInWindow("gallery-single");
        auto *infoItem = named(ui.root, "contextMenuItem_info");
        auto *favItem = named(ui.root, "contextMenuItem_favorite");
        auto *openItem = named(ui.root, "contextMenuItem_open");
        auto *copyItem = named(ui.root, "contextMenuItem_copy");
        auto *exportItem = named(ui.root, "contextMenuItem_export");
        auto *selectItem = named(ui.root, "contextMenuItem_select");
        QVERIFY(infoItem && infoItem->isVisible());
        QVERIFY(favItem && favItem->isVisible());
        QVERIFY(openItem && openItem->isVisible());
        QVERIFY(copyItem && copyItem->isVisible());
        QVERIFY(exportItem && exportItem->isVisible());
        QVERIFY(selectItem && selectItem->isVisible());
        auto *accInfo = QAccessible::queryAccessibleInterface(infoItem);
        QVERIFY(accInfo && accInfo->role() == QAccessible::MenuItem && !accInfo->text(QAccessible::Name).isEmpty());
        QVERIFY(ui.snapshot("gallery-menu"));

        // Click Get Info -> closes menu and opens info drawer showing tile 1.
        click(ui.window, infoItem);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_VERIFY(ui.backend->info()->isOpen());
        QTRY_COMPARE(ui.backend->info()->details().value("key").toString(), QString("icloud|info-1"));

        // 2. Right-click tile 0 (re-located after info drawer reflow) -> favorite via context menu.
        QQuickItem *tile0 = waitTile("icloud|info-0");
        QVERIFY(tile0);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        QCOMPARE(ui.backend->focusedIndex(), 0);
        favItem = named(ui.root, "contextMenuItem_favorite");
        QVERIFY(favItem && favItem->isVisible() && favItem->isEnabled());
        click(ui.window, favItem);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_COMPARE(ui.backend->favoritesCount(), 1);
        QVERIFY(ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());

        // 3. Copy and Export from gallery context menu.
        QGuiApplication::clipboard()->clear();
        tile0 = waitTile("icloud|info-0");
        QVERIFY(tile0);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        click(ui.window, named(ui.root, "contextMenuItem_copy"));
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_VERIFY(!QGuiApplication::clipboard()->image().isNull());
        const QColor copiedPixel = QGuiApplication::clipboard()->image().pixelColor(10, 10);
        QVERIFY2(copiedPixel.red() > 150 && copiedPixel.green() < 100, "Copied wrong photo pixels");

        const QString singleExport = ui.dir.filePath("ctx-export-0.jpg");
        ui.picker.enqueueSaveFile(singleExport);
        tile0 = waitTile("icloud|info-0");
        QVERIFY(tile0);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        click(ui.window, named(ui.root, "contextMenuItem_export"));
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_VERIFY(ui.window->findChild<QObject *>("exportDialog")->property("opened").toBool());
        settle(ui.window);
        QCOMPARE(ui.backend->exporter()->photoCount(), 1);
        click(ui.window, named(ui.root, "exportConfirmButton"));
        QTRY_VERIFY(!ui.window->findChild<QObject *>("exportDialog")->property("visible").toBool());
        QTRY_VERIFY(QImage(singleExport).size() == QSize(1600, 1200));
        const QColor singlePixel = QImage(singleExport).pixelColor(10, 10);
        QVERIFY2(singlePixel.red() > 150 && singlePixel.green() < 100, "Exported wrong photo pixels");

        // 4. Multi-select right-click preserves selection when clicking inside, clears when clicking outside.
        tile0 = waitTile("icloud|info-0");
        tile1 = waitTile("icloud|info-1");
        QQuickItem *tile2 = waitTile("icloud|info-2");
        QVERIFY(tile0 && tile1 && tile2);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        click(ui.window, named(ui.root, "contextMenuItem_select"));
        QTRY_COMPARE(ui.backend->selectedCount(), 1);
        click(ui.window, tile1, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->selectedCount(), 2);

        rightClick(ui.window, tile1);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        QCOMPARE(ui.backend->selectedCount(), 2);
        QVERIFY(!named(ui.root, "contextMenuItem_open"));
        for (const char *action : {"contextMenuItem_favorite", "contextMenuItem_copy", "contextMenuItem_export",
                                   "contextMenuItem_delete"})
            QVERIFY2(named(ui.root, action), action);
        auto *clearSelItem = named(ui.root, "contextMenuItem_clearSelection");
        QVERIFY(clearSelItem && clearSelItem->isVisible());
        click(ui.window, clearSelItem);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_COMPARE(ui.backend->selectedCount(), 0);

        // Re-select 0 & 1, then right-click tile 2 (outside selection) -> clears selection and focuses tile 2.
        click(ui.window, tile0, Qt::ControlModifier);
        click(ui.window, tile1, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->selectedCount(), 2);
        rightClick(ui.window, tile2);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        QCOMPARE(ui.backend->selectedCount(), 0);
        QCOMPARE(ui.backend->focusedIndex(), 2);
        QVERIFY(named(ui.root, "contextMenuItem_open"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));

        // 5. Keyboard open (Shift+F10), arrow navigation, Enter to Open viewer on tile 0.
        ui.backend->setFocusedIndex(0);
        pressKey(ui.window, Qt::Key_F10, Qt::ShiftModifier);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        checkMenuInWindow("gallery-keyboard");
        auto *kbOpen = named(ui.root, "contextMenuItem_open");
        auto *kbInfo = named(ui.root, "contextMenuItem_info");
        QVERIFY(kbOpen && kbInfo);
        QTRY_VERIFY(kbOpen->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(kbInfo->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Up);
        QTRY_VERIFY(kbOpen->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-0"));

        // 6. Viewer right-click: Get Info/Hide Info, Show in Places, Favorite, Actual Size/Zoom to Fit, Copy, Export.
        QTRY_VERIFY(ui.backend->info()->details().value("key").toString() == QString("icloud|info-0")
                    && ui.backend->info()->details().contains("latitude"));
        auto *viewerCanvas = named(ui.root, "viewerCanvas");
        QVERIFY(viewerCanvas);
        // Right-click near bottom-right corner to also verify viewport edge clamping.
        rightClick(ui.window, viewerCanvas, QPointF(viewerCanvas->width() - 12, viewerCanvas->height() - 12));
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        checkMenuInWindow("viewer-corner-clamp");
        QVERIFY(!named(ui.root, "contextMenuItem_open"));
        QVERIFY(named(ui.root, "contextMenuItem_info"));
        QVERIFY(named(ui.root, "contextMenuItem_showOnMap"));
        QVERIFY(named(ui.root, "contextMenuItem_favorite"));
        QVERIFY(named(ui.root, "contextMenuItem_zoomToggle"));
        QVERIFY(named(ui.root, "contextMenuItem_copy"));
        QVERIFY(named(ui.root, "contextMenuItem_export"));
        QVERIFY(ui.snapshot("viewer-menu"));

        // Zoom to Actual Size via context menu, then back to Fit.
        auto *viewerZoom = named(ui.root, "viewerZoom");
        QVERIFY(viewerZoom && !viewerZoom->property("userZoomed").toBool());
        click(ui.window, named(ui.root, "contextMenuItem_zoomToggle"));
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_VERIFY(viewerZoom->property("userZoomed").toBool());

        // Keyboard Menu key in viewer opens menu; Escape closes only the menu (not zoom or viewer).
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QVERIFY(ui.backend->viewerOpen());
        QVERIFY(viewerZoom->property("userZoomed").toBool());

        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        click(ui.window, named(ui.root, "contextMenuItem_zoomToggle"));
        QTRY_VERIFY(!viewerZoom->property("userZoomed").toBool());

        // Unfavorite from viewer context menu.
        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        click(ui.window, named(ui.root, "contextMenuItem_favorite"));
        QTRY_COMPARE(ui.backend->favoritesCount(), 0);
        QVERIFY(!ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());

        // Show in Places from viewer context menu.
        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        click(ui.window, named(ui.root, "contextMenuItem_showOnMap"));
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QVERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void contextMenuHidesUnavailableWriteActions() {
        UiHarness ui;
        ui.icloudWrites = false;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("context-menu-writes-off", "en", false, seedInfoCatalog, script, true));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        QVERIFY(!ui.backend->canFavorite());

        QQuickItem *tile0 = nullptr;
        QTRY_VERIFY((tile0 = ui.visibleTile("icloud|info-0")) != nullptr);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        QVERIFY(named(ui.root, "contextMenuItem_open"));
        QVERIFY(named(ui.root, "contextMenuItem_info"));
        QVERIFY(!named(ui.root, "contextMenuItem_favorite"));
        QVERIFY(!named(ui.root, "contextMenuItem_delete"));
        click(ui.window, named(ui.root, "contextMenuItem_open"));
        QTRY_VERIFY(ui.backend->viewerOpen());

        auto *viewerCanvas = named(ui.root, "viewerCanvas");
        QVERIFY(viewerCanvas);
        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        QVERIFY(named(ui.root, "contextMenuItem_info"));
        QVERIFY(!named(ui.root, "contextMenuItem_favorite"));
        QVERIFY(!named(ui.root, "contextMenuItem_delete"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QVERIFY(ui.backend->viewerOpen());

        // Del and Backspace do nothing when writes are off.
        pressKey(ui.window, Qt::Key_Delete);
        pressKey(ui.window, Qt::Key_Backspace);
        QTest::qWait(80);
        auto *delDlg = ui.window->findChild<QObject *>("deleteDialog");
        QVERIFY(delDlg && !delDlg->property("opened").toBool());
        QVERIFY(!QFile::exists(ui.dir.filePath("favorite.commands")));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void deletePhotoAndVideoFromContextMenuAndShortcut_data() {
        scrubberViewportAndReflow_data();
    }

    void deletePhotoAndVideoFromContextMenuAndShortcut() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto mode = [&](const char *value) { return writeFile(ui.dir.filePath("favorite.mode"), value); };
        auto seed = [](const QString &data, const QString &root) {
            if (!seedInfoCatalog(data, root))
                return false;
            return execCatalog(data,
                "UPDATE masters SET item_type='video' WHERE master_id=(SELECT master_id FROM assets WHERE asset_id='info-1');");
        };
        QVERIFY(ui.init(QStringLiteral("workflow-delete-%1-%2").arg(language, light ? "light" : "dark"),
                        language, light, seed, script, true));
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QTRY_VERIFY(ui.backend->canDelete());
        QTRY_COMPARE(ui.backend->totalCount(), 3);

        auto isDeletedInDb = [&](const char *assetId) -> bool {
            return queryCatalog(ui.dir.filePath("data"), QByteArray("SELECT is_deleted FROM assets WHERE source_id='icloud' AND asset_id='")
                                                       + assetId + '\'') == "1";
        };
        auto waitTile = [&](const QString &key) -> QQuickItem * {
            settle(ui.window);
            QQuickItem *found = nullptr;
            (void)QTest::qWaitFor([&]() {
                found = ui.visibleTile(key);
                return found != nullptr && found->isVisible() && found->width() > 0 && found->height() > 0;
            }, 3000);
            settle(ui.window);
            return ui.visibleTile(key);
        };

        QQuickItem *tile0 = nullptr;
        // 1. Right-click tile 0 -> Delete… -> Cancel is default focused; pressing Return aborts safely.
        tile0 = waitTile("icloud|info-0");
        QVERIFY(tile0);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        auto *delMenuItem = named(ui.root, "contextMenuItem_delete");
        QVERIFY(delMenuItem && delMenuItem->isVisible() && delMenuItem->isEnabled());
        click(ui.window, delMenuItem);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
        auto *cancelBtn = named(ui.root, "deleteCancelButton");
        auto *confirmBtn = named(ui.root, "deleteConfirmButton");
        auto *dlgText = named(ui.root, "deleteDialogText");
        QVERIFY(cancelBtn && confirmBtn && dlgText);
        QCOMPARE(dlgText->property("textFormat").toInt(), int(Qt::PlainText));
        QVERIFY(dlgText->property("text").toString().contains("IMG_4821.HEIC"));
        QTRY_VERIFY(cancelBtn->hasActiveFocus());
        QVERIFY(ui.snapshot("delete-dialog"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
        QCOMPARE(ui.backend->totalCount(), 3);
        QVERIFY(!isDeletedInDb("info-0"));
        QVERIFY(!QFile::exists(ui.dir.filePath("favorite.commands")));

        // 2. Held failure: disables concurrent writes while pending, preserves photo and DB on failure.
        QVERIFY(mode("hold-fail"));
        rightClick(ui.window, waitTile("icloud|info-0"));
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        click(ui.window, named(ui.root, "contextMenuItem_delete"));
        QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
        QTRY_VERIFY(ui.backend->deleteTarget().value("pending").toBool());
        QVERIFY(!ui.backend->deleteTarget().value("enabled").toBool());
        QVERIFY(!ui.backend->favoriteTarget().value("enabled").toBool());
        QVERIFY(writeFile(ui.dir.filePath("favorite.release"), "release"));
        QTRY_VERIFY(!ui.backend->errorMessage().isEmpty());
        QTRY_VERIFY(ui.backend->deleteTarget().value("enabled").toBool());
        QCOMPARE(ui.backend->totalCount(), 3);
        QVERIFY(!isDeletedInDb("info-0"));
        ui.backend->clearNotice();

        // 3. Explicit retry succeeds and removes photo from grid and SQLite active set.
        QVERIFY(QFile::remove(ui.dir.filePath("favorite.release")));
        QVERIFY(mode("success"));
        rightClick(ui.window, waitTile("icloud|info-0"));
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        click(ui.window, named(ui.root, "contextMenuItem_delete"));
        QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QVERIFY(isDeletedInDb("info-0"));
        QCOMPARE(ui.backend->rowModel()->indexForKey("icloud|info-0"), -1);
        QTRY_VERIFY(!ui.backend->noticeMessage().isEmpty());

        // 4. Open video (info-1) in viewer: right-click shows Delete…, Del key opens dialog, confirm advances to info-2.
        ui.backend->openViewer(0);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-1"));
        QVERIFY(ui.backend->viewerAsset().value("isVideo").toBool());
        auto *viewerCanvas = named(ui.root, "viewerCanvas");
        QVERIFY(viewerCanvas);
        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        QVERIFY(named(ui.root, "contextMenuItem_delete"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));

        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QVERIFY(isDeletedInDb("info-1"));
        QVERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-2"));

        // 5. Deleting the last item in the viewer closes the viewer cleanly.
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY(isDeletedInDb("info-2"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void contextMenuPreservesIdentityFocusAndViewerExport() {
        UiHarness ui;
        auto seed = [](const QString &data, const QString &root) {
            if (!seedInfoCatalog(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            const QList<QPair<QString, QColor>> items = {
                {"icloud|info-0", QColor("#d04040")},
                {"icloud|info-1", QColor("#40a060")},
                {"icloud|info-2", QColor("#4060d0")},
            };
            for (const auto &it : items) {
                QImage img(1600, 1200, QImage::Format_RGB32);
                img.fill(it.second);
                QByteArray jpeg;
                QBuffer buf(&jpeg);
                buf.open(QIODevice::WriteOnly);
                if (!img.save(&buf, "JPEG"))
                    return false;
                if (cache.storeBytes(it.first, chitra::CacheTier::Display, "jpg", jpeg).isEmpty()
                    || cache.storeBytes(it.first, chitra::CacheTier::Original, "jpg", jpeg).isEmpty())
                    return false;
            }
            return true;
        };
        const QString reloadSidecar = fakeSidecar(ui.dir.path(), R"PY(
serve(auth_resume=lambda msg: auth(apple_id=''),
      sync_start=lambda msg: emit('catalog_batch', inserted=1, updated=0, deleted=0))
)PY");
        QVERIFY(!reloadSidecar.isEmpty());
        QVERIFY(ui.init("context-menu-regressions", "en", false, seed, reloadSidecar, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);

        // 1. Viewer exports take the displayed photo even when a grid multi-selection exists.
        ui.backend->toggleSelected(0);
        ui.backend->toggleSelected(1);
        QCOMPARE(ui.backend->selectedCount(), 2);
        ui.backend->openViewer(2);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-2"));

        const QString viewerExport = ui.dir.filePath("viewer-only-export.jpg");
        const int dirBefore = ui.picker.directoryRequests;
        ui.picker.enqueueSaveFile(viewerExport);
        auto *viewerCanvas = named(ui.root, "viewerCanvas");
        QVERIFY(viewerCanvas);
        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        click(ui.window, named(ui.root, "contextMenuItem_export"));
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        auto *exportDialog = ui.window->findChild<QObject *>("exportDialog");
        QTRY_VERIFY(exportDialog->property("opened").toBool());
        settle(ui.window);
        QCOMPARE(ui.backend->exporter()->photoCount(), 1);
        QVERIFY(named(ui.root, "exportConfirmButton")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!exportDialog->property("visible").toBool());
        QTRY_VERIFY(QImage(viewerExport).size() == QSize(1600, 1200));
        QCOMPARE(ui.picker.directoryRequests, dirBefore);
        const QColor exportedPixel = QImage(viewerExport).pixelColor(10, 10);
        QVERIFY2(exportedPixel.blue() > 150 && exportedPixel.red() < 100,
                 "Viewer Export exported the retained grid selection instead of info-2");

        // Ctrl+Shift+S skips the dialog and hands out the displayed photo's original, byte for byte.
        QByteArray originalBytes;
        {
            chitra::CatalogDb db(ui.dir.filePath("data/catalog.db"));
            QVERIFY(db.openExisting());
            const chitra::CacheManager cache(&db, ui.dir.filePath("cache"));
            originalBytes = fixtures::readFile(cache.lookupPath("icloud|info-2", chitra::CacheTier::Original, false));
        }
        QVERIFY(!originalBytes.isEmpty());
        const QString viewerOriginal = ui.dir.filePath("viewer-original.jpg");
        ui.picker.enqueueSaveFile(viewerOriginal);
        QTRY_VERIFY(ui.window->activeFocusItem() != nullptr);
        pressKey(ui.window, Qt::Key_S, Qt::ControlModifier | Qt::ShiftModifier);
        QVERIFY(!ui.backend->exporter()->asking());
        QTRY_COMPARE(fixtures::readFile(viewerOriginal), originalBytes);
        QVERIFY(!ui.backend->exporter()->asking());
        QVERIFY(!exportDialog->property("visible").toBool());
        QCOMPARE(ui.picker.directoryRequests, dirBefore);

        // 2. Async menu rebuild while open preserves keyboard focus by action ID.
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        auto *infoItem = named(ui.root, "contextMenuItem_info");
        auto *zoomItem = named(ui.root, "contextMenuItem_zoomToggle");
        QVERIFY(infoItem && zoomItem);
        QTRY_VERIFY(infoItem->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(zoomItem->hasActiveFocus());
        // Flipping info.open changes the "Get Info"/"Hide Info" text and rebuilds menu items.
        ui.backend->info()->toggle();
        QTRY_VERIFY(ui.backend->info()->isOpen());
        settle(ui.window);
        QTRY_VERIFY(named(ui.root, "contextMenuItem_zoomToggle")
                    && named(ui.root, "contextMenuItem_zoomToggle")->hasActiveFocus());
        auto *viewerZoom = named(ui.root, "viewerZoom");
        QVERIFY(viewerZoom && !viewerZoom->property("userZoomed").toBool());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_VERIFY(viewerZoom->property("userZoomed").toBool());
        ui.backend->closeViewer();
        QTRY_VERIFY(!ui.backend->viewerOpen());
        ui.backend->clearSelection();

        // 3. Inserting a newer photo while the grid context menu is open keeps targeting the original asset key.
        settle(ui.window);
        QQuickItem *tile1 = nullptr;
        QTRY_VERIFY((tile1 = ui.visibleTile("icloud|info-1")) != nullptr);
        settle(ui.window);
        tile1 = ui.visibleTile("icloud|info-1");
        QVERIFY(tile1);
        rightClick(ui.window, tile1);
        QTRY_VERIFY(popupOpen(ui, "contextMenu"));
        QCOMPARE(ui.backend->focusedIndex(), 1);
        {
            chitra::CatalogDb db(ui.dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::LightAsset newer;
            newer.sourceId = "icloud";
            newer.assetId = "info-newer";
            newer.filename = "IMG_9999.HEIC";
            newer.localDay = 20250316;
            newer.captureEpochMs = QDateTime(QDate(2025, 3, 16), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            newer.width = 1600;
            newer.height = 1200;
            QVector<chitra::LightAsset> all = db.loadLightAssets({});
            all.prepend(newer);
            QVERIFY(fixtures::seedAssets(db, "icloud", all));
        }
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->totalCount(), 4);
        QTRY_COMPARE(ui.backend->rowModel()->indexForKey("icloud|info-1"), 2);
        QVERIFY(popupOpen(ui, "contextMenu"));
        click(ui.window, named(ui.root, "contextMenuItem_open"));
        QTRY_VERIFY(!popupOpen(ui, "contextMenu"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-1"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #17: Open with… from the menu and Ctrl+O, in the grid and the viewer, hands over the
    // photo or video it was asked for, and leaves the keys where they were. It takes one item
    // at a time: with several selected neither is on offer.
    void openWithFromMenuAndKeyboard() {
        UiHarness ui;
        const auto seed = [](const QString &data, const QString &root) {
            if (!seedInfoCatalog(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            QVector<chitra::LightAsset> assets = db.loadLightAssets({});
            assets[2].flags |= chitra::FlagVideo;
            assets[2].filename = "IMG_4823.MOV";
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            QImage img(160, 120, QImage::Format_RGB32);
            img.fill(QColor("#d04040"));
            QByteArray jpeg;
            QBuffer buf(&jpeg);
            buf.open(QIODevice::WriteOnly);
            return img.save(&buf, "JPEG")
                && !cache.storeBytes("icloud|info-0", chitra::CacheTier::Display, "jpg", jpeg).isEmpty()
                && !cache.storeBytes("icloud|info-1", chitra::CacheTier::Display, "jpg", jpeg).isEmpty()
                && !cache.storeBytes("icloud|info-0", chitra::CacheTier::Original, "heic", "original-0").isEmpty()
                && !cache.storeBytes("icloud|info-1", chitra::CacheTier::Original, "heic", "original-1").isEmpty()
                && !cache.storeBytes("icloud|info-2", chitra::CacheTier::Original, "mov", "original-2").isEmpty();
        };
        QVERIFY(ui.init("open-with", "en", false, seed));
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        const auto opened = [&] {
            QStringList out;
            for (const QUrl &url : std::as_const(ui.openedUrls)) {
                QFile file(url.toLocalFile());
                out << url.fileName() + "=" + (file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : "unreadable");
            }
            return out;
        };
        auto *menu = ui.window->findChild<QObject *>("contextMenu");
        QVERIFY(menu);
        const auto menuOpen = [&] { return menu->property("opened").toBool(); };

        // Grid, by mouse: the photo under the pointer, not the focused one.
        QTRY_VERIFY(ui.visibleTile("icloud|info-1"));
        settle(ui.window);
        rightClick(ui.window, ui.visibleTile("icloud|info-1"));
        QTRY_VERIFY(menuOpen());
        auto *item = named(ui.root, "contextMenuItem_openWith");
        QVERIFY(item && item->isVisible());
        click(ui.window, item);
        QTRY_COMPARE(opened(), QStringList({"IMG_4822.HEIC=original-1"}));
        QTRY_VERIFY(!menuOpen());

        // The grid has the keys again: on to the video, and Ctrl+O.
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->focusedIndex(), 2);
        pressKey(ui.window, Qt::Key_O, Qt::ControlModifier);
        QTRY_COMPARE(opened().size(), 2);
        QCOMPARE(opened().last(), QString("IMG_4823.MOV=original-2"));
        QVERIFY(ui.hasVisibleLibraryFocus());

        // Several selected: not in the menu, and the shortcut does nothing.
        ui.backend->toggleSelected(0);
        ui.backend->toggleSelected(1);
        pressKey(ui.window, Qt::Key_O, Qt::ControlModifier);
        rightClick(ui.window, ui.visibleTile("icloud|info-1"));
        QTRY_VERIFY(menuOpen());
        QVERIFY(named(ui.root, "contextMenuItem_export"));
        QVERIFY(!named(ui.root, "contextMenuItem_openWith"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menuOpen());
        ui.backend->clearSelection();

        // Viewer: Ctrl+O, then the menu by keyboard alone.
        ui.backend->openViewer(0);
        QTRY_VERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_O, Qt::ControlModifier);
        QTRY_COMPARE(opened().size(), 3); // so the one with a selection opened nothing
        QCOMPARE(opened().last(), QString("IMG_4821.HEIC=original-0"));
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(menuOpen());
        for (int i = 0; i < 12 && menu->property("focusedActionId").toString() != "openWith"; ++i)
            pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(menu->property("focusedActionId").toString(), QString("openWith"));
        // Viewer info arriving mid-menu rebuilds the Repeater delegates; focus must stay on
        // openWith synchronously so an immediate Return is not dropped (#713).
        emit ui.backend->info()->detailsChanged();
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(opened().size(), 4);
        QCOMPARE(opened().last(), QString("IMG_4821.HEIC=original-0"));
        QTRY_VERIFY(!menuOpen());
        // The viewer still has the keys: step on, open that one, close.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerIndex(), 1);
        pressKey(ui.window, Qt::Key_O, Qt::ControlModifier);
        QTRY_COMPARE(opened().size(), 5);
        QCOMPARE(opened().last(), QString("IMG_4822.HEIC=original-1"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void deleteFailurePlacesAndNavigationRegressions() {
        auto seedGeo = [](const QString &data, const QString &root) {
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            struct Spec { const char *id; int w; int h; QColor color; int min; };
            const Spec specs[] = {
                {"geo-0", 1600, 1200, QColor("#d04040"), 30},
                {"geo-1", 800, 600, QColor("#40a060"), 20},
                {"geo-2", 1200, 900, QColor("#4060d0"), 10},
            };
            QVector<chitra::LightAsset> assets;
            for (const Spec &s : specs) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QLatin1String(s.id);
                a.filename = QString("%1.JPG").arg(QLatin1String(s.id));
                a.thumbChecksum = QString("t-%1").arg(QLatin1String(s.id));
                a.localDay = 20250315;
                a.captureEpochMs = QDateTime(QDate(2025, 3, 15), QTime(12, s.min), QTimeZone::UTC).toMSecsSinceEpoch();
                a.width = s.w;
                a.height = s.h;
                assets.push_back(a);

                QImage img(s.w, s.h, QImage::Format_RGB32);
                img.fill(s.color);
                QByteArray jpeg;
                QBuffer buf(&jpeg);
                buf.open(QIODevice::WriteOnly);
                if (!img.save(&buf, "JPEG"))
                    return false;
                if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "jpg", jpeg).isEmpty()
                    || cache.storeBytes(a.compositeKey(), chitra::CacheTier::Display, "jpg", jpeg).isEmpty())
                    return false;
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            for (const Spec &s : specs) {
                if (!db.setAssetLocation("icloud", QLatin1String(s.id), 38.7139, -9.1334))
                    return false;
            }
            return true;
        };
        auto isDeletedInDb = [](const QString &dbPath, const char *assetId) -> bool {
            return queryCatalog(QFileInfo(dbPath).path(), QByteArray("SELECT is_deleted FROM assets WHERE source_id='icloud' AND asset_id='")
                                                       + assetId + '\'') == "1";
        };

        // Part A: Del blocked in Years; Places viewer index/dimensions/drawer & history pruning.
        {
            UiHarness ui;
            const QString script = ui.dir.filePath("favorite.py");
            QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
            QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
            const auto mode = [&](const char *v) { return writeFile(ui.dir.filePath("favorite.mode"), v); };
            QVERIFY(ui.init("delete-places-regressions", "en", false, seedGeo, script, true));
            QTRY_VERIFY(ui.backend->canDelete());
            QTRY_COMPARE(ui.backend->totalCount(), 3);

            // 1. Del/Backspace shortcut is ignored in Years compressed view.
            ui.backend->setGridGranularity("years");
            QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
            pressKey(ui.window, Qt::Key_Delete);
            pressKey(ui.window, Qt::Key_Backspace);
            QTest::qWait(80);
            QVERIFY(!popupOpen(ui, "deleteDialog"));

            ui.backend->setGridGranularity("days");
            QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));

            // 1b. Clicking a gallery tile then pressing Backspace or Del opens the confirmation dialog;
            // same after double-clicking into the viewer.
            settle(ui.window);
            QQuickItem *geoTile0 = nullptr;
            QTRY_VERIFY((geoTile0 = ui.visibleTile("icloud|geo-0")) != nullptr);
            click(ui.window, geoTile0);
            QTRY_COMPARE(ui.backend->focusedIndex(), 0);
            pressKey(ui.window, Qt::Key_Backspace);
            QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));

            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));

            doubleClick(ui.window, geoTile0);
            QTRY_VERIFY(ui.backend->viewerOpen());
            QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("geo-0"));
            pressKey(ui.window, Qt::Key_Backspace);
            QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
            ui.backend->closeViewer();
            QTRY_VERIFY(!ui.backend->viewerOpen());

            // 2. Open Places, open drawer (3 photos), open geo-0 in Places viewer.
            ui.backend->openMap();
            QTRY_COMPARE(ui.backend->activeView(), QString("map"));
            QTRY_COMPARE(ui.backend->mapController()->totalGeoCount(), 3);
            ui.backend->mapController()->openVisiblePhotosDrawer();
            QTRY_VERIFY(ui.backend->mapController()->drawerOpen());
            QCOMPARE(ui.backend->mapController()->drawerPhotos().size(), 3);
            ui.backend->mapController()->openDrawerPhoto(0);
            QTRY_VERIFY(ui.backend->viewerOpen());
            QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("geo-0"));

            // 3. Hold delete of geo-0, step viewer right to geo-1 -> ack keeps viewer on geo-1 (does not jump to geo-2).
            QVERIFY(mode("hold"));
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
            click(ui.window, named(ui.root, "deleteConfirmButton"));
            QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
            QTRY_VERIFY(ui.backend->deleteTarget().value("pending").toBool());
            pressKey(ui.window, Qt::Key_Right);
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("geo-1"));
            QVERIFY(writeFile(ui.dir.filePath("favorite.release"), "release"));
            QTRY_VERIFY(!ui.backend->deleteTarget().value("pending").toBool());
            QTRY_COMPARE(ui.backend->totalCount(), 2);
            QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("geo-1"));
            QTRY_COMPARE(ui.backend->mapController()->drawerPhotos().size(), 2);
            QVERIFY(isDeletedInDb(ui.dir.filePath("data/catalog.db"), "geo-0"));

            // 4. Delete active geo-1 in Places viewer -> advances to geo-2 with geo-2's dimensions via noteViewerPhoto().
            QVERIFY(QFile::remove(ui.dir.filePath("favorite.release")));
            QVERIFY(mode("success"));
            QTRY_COMPARE(ui.backend->viewerContentWidth(), 800);
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
            click(ui.window, named(ui.root, "deleteConfirmButton"));
            QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("geo-2"));
            QTRY_COMPARE(ui.backend->viewerContentWidth(), 1200);
            QTRY_COMPARE(ui.backend->viewerContentHeight(), 900);
            QTRY_COMPARE(ui.backend->mapController()->drawerPhotos().size(), 1);
            QVERIFY(isDeletedInDb(ui.dir.filePath("data/catalog.db"), "geo-1"));

            // 5. Switch to All Photos, delete geo-2 there, then goBack() -> Places history never reopens deleted geo-2.
            ui.backend->showSource("");
            QTRY_COMPARE(ui.backend->activeView(), QString("all"));
            QTRY_VERIFY(!ui.backend->viewerOpen());
            QTRY_COMPARE(ui.backend->totalCount(), 1);
            QTRY_VERIFY(ui.backend->deleteTarget().value("enabled").toBool());
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
            click(ui.window, named(ui.root, "deleteConfirmButton"));
            QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
            QTRY_COMPARE(ui.backend->totalCount(), 0);
            QVERIFY(isDeletedInDb(ui.dir.filePath("data/catalog.db"), "geo-2"));
            QVERIFY(!ui.backend->mapController()->drawerOpen());

            ui.backend->goBack();
            QTRY_COMPARE(ui.backend->activeView(), QString("map"));
            QTest::qWait(80);
            QVERIFY(!ui.backend->viewerOpen());
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }

        // Part B: Capability loss while dialog is open closes it; sidecar crash preserves SQLite state.
        {
            UiHarness ui;
            const QString script = ui.dir.filePath("favorite.py");
            QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
            QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
            QVERIFY(ui.init("delete-crash-and-revoke", "en", false, seedGeo, script, true));
            QTRY_VERIFY(ui.backend->canDelete());
            QTRY_COMPARE(ui.backend->totalCount(), 3);

            // Open confirmation dialog, then revoke capability via signOut -> dialog closes automatically.
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
            ui.backend->signOut();
            QTRY_VERIFY(!ui.backend->canDelete());
            QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
            QCOMPARE(ui.backend->totalCount(), 3);
            QVERIFY(!isDeletedInDb(ui.dir.filePath("data/catalog.db"), "geo-0"));
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }

        // Part C: Sidecar crash during delete revokes capability, shows error, and preserves SQLite state.
        {
            UiHarness ui;
            const QString script = ui.dir.filePath("favorite.py");
            QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
            QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
            const auto mode = [&](const char *v) { return writeFile(ui.dir.filePath("favorite.mode"), v); };
            QVERIFY(ui.init("delete-sidecar-crash", "en", false, seedGeo, script, true));
            QTRY_VERIFY(ui.backend->canDelete());
            QTRY_COMPARE(ui.backend->totalCount(), 3);

            QVERIFY(mode("crash"));
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(popupOpen(ui, "deleteDialog"));
            click(ui.window, named(ui.root, "deleteConfirmButton"));
            QTRY_VERIFY(!popupOpen(ui, "deleteDialog"));
            QTRY_VERIFY(!ui.backend->canDelete());
            QTRY_VERIFY(!ui.backend->errorMessage().isEmpty());
            QCOMPARE(ui.backend->totalCount(), 3);
            QVERIFY(!isDeletedInDb(ui.dir.filePath("data/catalog.db"), "geo-0"));
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    void sidebarFluidAndDraggableWidth_data() {
        QTest::addColumn<QString>("language");
        QTest::addRow("en") << QString("en");
        QTest::addRow("ar") << QString("ar");
    }
    void sidebarFluidAndDraggableWidth() {
        QFETCH(QString, language);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("sidebar-resize-%1").arg(language), language, false, seedMultiYearCatalog));
        const bool rtl = language == "ar";
        auto *sidebar = named(ui.root, "sidebar");
        auto *handle = named(ui.root, "sidebarResizeHandle");
        auto *grip = named(ui.root, "sidebarResizeGrip");
        QVERIFY(sidebar && handle && grip && grip->isVisible());
        QVERIFY(sceneRect(handle).adjusted(-1, -1, 1, 1).contains(sceneRect(grip)));

        // Automatic fluid width expands on large monitors.
        ui.window->resize(2080, 1386);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(2080, 1386));
        settle(ui.window);
        QVERIFY2(sidebar->width() > 260, qPrintable(QString::number(sidebar->width())));
        QCOMPARE(ui.backend->sidebarWidth(), 0);

        // Dragging near BOTH edges of the 9px handle delivers pointer events cleanly.
        const qreal beforeDrag = sidebar->width();
        const int widenDelta = rtl ? -60 : 60;
        const QPoint leftEdge = handle->mapToScene(QPointF(1.0, handle->height() / 2.0)).toPoint();
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, leftEdge);
        QTest::mouseMove(ui.window, leftEdge + QPoint(widenDelta, 0));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, leftEdge + QPoint(widenDelta, 0));
        settle(ui.window);
        QVERIFY2(ui.backend->sidebarWidth() >= int(beforeDrag) + 50,
                 qPrintable(QStringLiteral("left-edge before=%1 after=%2").arg(beforeDrag).arg(ui.backend->sidebarWidth())));
        const int afterWiden = ui.backend->sidebarWidth();
        const QPoint rightEdge = handle->mapToScene(QPointF(handle->width() - 1.0, handle->height() / 2.0)).toPoint();
        const int narrowDelta = rtl ? 40 : -40;
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, rightEdge);
        QTest::mouseMove(ui.window, rightEdge + QPoint(narrowDelta, 0));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, rightEdge + QPoint(narrowDelta, 0));
        settle(ui.window);
        QVERIFY2(ui.backend->sidebarWidth() <= afterWiden - 30,
                 qPrintable(QStringLiteral("right-edge before=%1 after=%2").arg(afterWiden).arg(ui.backend->sidebarWidth())));
        const int saved = ui.backend->sidebarWidth();

        // Shrinking the window clamps the rendered width without clobbering the saved preference.
        ui.window->resize(720, 480);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        settle(ui.window);
        QVERIFY(sidebar->width() <= qRound(720 * 0.4) + 1);
        QCOMPARE(ui.backend->sidebarWidth(), saved);

        // Double-clicking the handle resets back to automatic fluid width.
        const QPoint dbl = handle->mapToScene(QPointF(handle->width() / 2.0, handle->height() / 2.0)).toPoint();
        QTest::mouseDClick(ui.window, Qt::LeftButton, Qt::NoModifier, dbl);
        settle(ui.window);
        QCOMPARE(ui.backend->sidebarWidth(), 0);
        QTRY_COMPARE(int(sidebar->width()), 220);

        // Keyboard resizing (RTL-aware) and focus safety without moving grid selection.
        const int focusedBefore = ui.backend->focusedIndex();
        handle->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(handle->hasActiveFocus());
        const int widthBeforeKeys = int(sidebar->width());
        const Qt::Key widenKey = rtl ? Qt::Key_Left : Qt::Key_Right;
        const Qt::Key narrowKey = rtl ? Qt::Key_Right : Qt::Key_Left;
        pressKey(ui.window, widenKey);
        QTRY_COMPARE(ui.backend->sidebarWidth(), widthBeforeKeys + 12);
        pressKey(ui.window, widenKey, Qt::ShiftModifier);
        QTRY_COMPARE(ui.backend->sidebarWidth(), widthBeforeKeys + 44);
        pressKey(ui.window, narrowKey);
        QTRY_COMPARE(ui.backend->sidebarWidth(), widthBeforeKeys + 32);
        pressKey(ui.window, Qt::Key_Home);
        QTRY_COMPARE(ui.backend->sidebarWidth(), 180);
        pressKey(ui.window, Qt::Key_End);
        QTRY_COMPARE(ui.backend->sidebarWidth(), qMin(400, qRound(720 * 0.4)));
        // Modified shortcuts (Ctrl+0 zoom reset, Alt+Left/Right history) still work while focused.
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        const int widthBeforeShortcuts = ui.backend->sidebarWidth();
        pressChar(ui.window, '-');
        QTRY_VERIFY(gridArea->property("currentTileZoom").toReal() < 1.0);
        handle->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(handle->hasActiveFocus());
        pressKey(ui.window, Qt::Key_0, Qt::ControlModifier);
        QTRY_COMPARE(gridArea->property("currentTileZoom").toReal(), 1.0);
        QCOMPARE(ui.backend->sidebarWidth(), widthBeforeShortcuts);
        ui.backend->setView("favorites");
        QTRY_COMPARE(ui.backend->activeView(), QString("favorites"));
        handle->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(handle->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->sidebarWidth(), widthBeforeShortcuts);
        pressKey(ui.window, Qt::Key_Right, Qt::AltModifier);
        QTRY_COMPARE(ui.backend->activeView(), QString("favorites"));
        QCOMPARE(ui.backend->sidebarWidth(), widthBeforeShortcuts);
        // Space while the handle has focus is consumed without opening a photo or resetting width.
        pressKey(ui.window, Qt::Key_Space);
        settle(ui.window);
        QVERIFY(!ui.backend->viewerOpen());
        QCOMPARE(ui.backend->sidebarWidth(), widthBeforeShortcuts);
        ui.backend->setView("all");
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        QTRY_VERIFY(!ui.backend->viewLoading() && ui.backend->totalCount() == 648);
        QTRY_COMPARE(ui.backend->focusedIndex(), focusedBefore);
        handle->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(handle->hasActiveFocus());
        pressKey(ui.window, Qt::Key_0);
        QTRY_COMPARE(ui.backend->sidebarWidth(), 0);
        QTRY_COMPARE(int(sidebar->width()), 220);
        QCOMPARE(ui.backend->focusedIndex(), focusedBefore);

        // Screen-reader actions and accessible value/range interface stay in sync.
        auto *iface = QAccessible::queryAccessibleInterface(handle);
        QVERIFY(iface && iface->actionInterface() && iface->valueInterface());
        auto *actions = iface->actionInterface();
        auto *val = iface->valueInterface();
        QCOMPARE(val->minimumValue().toInt(), 180);
        QCOMPARE(val->maximumValue().toInt(), qMin(400, qRound(720 * 0.4)));
        QTRY_COMPARE(val->currentValue().toInt(), 220);
        actions->doAction(QAccessibleActionInterface::increaseAction());
        QTRY_COMPARE(ui.backend->sidebarWidth(), 236);
        QTRY_COMPARE(val->currentValue().toInt(), 236);
        actions->doAction(QAccessibleActionInterface::decreaseAction());
        QTRY_COMPARE(ui.backend->sidebarWidth(), 220);
        QTRY_COMPARE(val->currentValue().toInt(), 220);
        val->setCurrentValue(250);
        QTRY_COMPARE(ui.backend->sidebarWidth(), 250);
        QTRY_COMPARE(val->currentValue().toInt(), 250);
        actions->doAction(QAccessibleActionInterface::pressAction());
        QTRY_COMPARE(ui.backend->sidebarWidth(), 0);
        QTRY_COMPARE(val->currentValue().toInt(), 220);

        // Hiding the sidebar while the handle is focused hands focus back to visible content.
        handle->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(handle->hasActiveFocus());
        pressChar(ui.window, 'S');
        QTRY_VERIFY(!sidebar->isVisible());
        QTRY_VERIFY(!handle->hasActiveFocus());
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        pressChar(ui.window, 'S');
        QTRY_VERIFY(sidebar->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void widenedSidebarGivesWayToInfo_data() {
        QTest::addColumn<QString>("language");
        QTest::newRow("en") << "en";
        QTest::newRow("ar") << "ar";
    }

    // With the Info panel open in a narrow window, a widened sidebar leaves the photos their
    // room, and is as wide as it was once the panel closes.
    void widenedSidebarGivesWayToInfo() {
        QFETCH(QString, language);
        UiHarness ui;
        const auto seed = [](const QString &data, const QString &root) {
            return seedMultiYearCatalog(data, root)
                && execCatalog(data, "INSERT INTO albums (source_id, album_id, kind, title) "
                                     "VALUES ('icloud', 'long', 'album', 'Autumn in the mountains with the whole family');"
                                     "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT source_id, 'long', asset_id FROM assets;");
        };
        QVERIFY(ui.init("sidebar-info-" + language, language, false, seed));
        ui.backend->setSidebarWidth(360);
        auto *sidebar = named(ui.root, "sidebar");
        auto *area = named(ui.root, "gridArea");
        auto *handle = named(ui.root, "sidebarResizeHandle");
        QTRY_COMPARE(sidebar->width(), 360.0);
        const auto tilesFit = [&] {
            const int columns = area->property("computedColumns").toInt();
            const int tiles = columns * area->property("tileSize").toInt() + (columns - 1) * area->property("tileGap").toInt();
            const qreal room = area->width() - area->property("scrubberWidth").toReal() - 24;
            return columns >= 2 && tiles > 0 && tiles <= room;
        };
        for (const int width : {720, 680}) { // the narrowest with room for all three
            ui.window->resize(width, 480);
            QTRY_COMPARE(ui.root->width(), qreal(width));
            QTRY_COMPARE(sidebar->width(), qreal(qRound(width * 0.4)));
            ui.backend->info()->setOpen(true);
            QTRY_COMPARE(sidebar->width(), width == 720 ? 220.0 : 180.0);
            settle(ui.window);
            QVERIFY(area->property("scrubberWidth").toInt() > 0);
            // The search and the buttons of the bar keep clear of its end, whatever the title (#947).
            const QRectF bar = sceneRect(named(ui.root, "gridBar")).adjusted(15, 0, -15, 0);
            const auto barFits = [&] {
                return bar.contains(sceneRect(named(ui.root, "gridInfoButton"))) && bar.contains(sceneRect(named(ui.root, "searchBox")));
            };
            QVERIFY(barFits());
            ui.backend->openAlbum("icloud", "long");
            QTRY_COMPARE(named(ui.root, "viewHeading")->property("text").toString(), ui.backend->activeAlbumTitle());
            settle(ui.window);
            QVERIFY(barFits());
            QVERIFY(named(ui.root, "viewHeading")->width() >= 48);
            QVERIFY(ui.snapshot(QString::number(width) + "-album"));
            ui.backend->setView("all");
            QTRY_VERIFY(area->property("scrubberWidth").toInt() > 0);
            settle(ui.window);
            QVERIFY2(tilesFit(), qPrintable(QStringLiteral("%1 wide in %2").arg(area->width()).arg(width)));
            QVERIFY(ui.snapshot(QString::number(width)));
            // Neither the slider following its limit nor a key at the limit saves the narrower width.
            handle->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, language == "ar" ? Qt::Key_Left : Qt::Key_Right);
            pressKey(ui.window, Qt::Key_End);
            const QPoint grip = handle->mapToScene(QPointF(handle->width() / 2, handle->height() / 2)).toPoint();
            const QPoint wider = grip + QPoint(language == "ar" ? -40 : 40, 0);
            QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, grip);
            QTest::mouseMove(ui.window, wider);
            QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, wider);
            settle(ui.window);
            QCOMPARE(ui.backend->sidebarWidth(), 360);
            ui.backend->info()->setOpen(false);
            QTRY_COMPARE(sidebar->width(), qreal(qRound(width * 0.4)));
        }

        // A pinned Heatmap takes more of the photos' room.
        ui.backend->setTimelineStyle("heatmap");
        ui.backend->setHeatmapPinned(true);
        QTRY_VERIFY(area->property("scrubberWidth").toInt() > 150);
        ui.backend->info()->setOpen(true);
        for (const int width : {720, 700}) {
            ui.window->resize(width, 480);
            QTRY_COMPARE(ui.root->width(), qreal(width));
            settle(ui.window);
            QCOMPARE(sidebar->isVisible(), width == 720);
            QVERIFY2(tilesFit(), qPrintable(QStringLiteral("%1 wide in %2").arg(area->width()).arg(width)));
        }
        ui.backend->info()->setOpen(false);
        ui.backend->setHeatmapPinned(false);
        ui.backend->setTimelineStyle("ribbon");

        // Narrower still, the sidebar and the panel take turns.
        ui.window->resize(620, 480);
        QTRY_COMPARE(ui.root->width(), 620.0);
        auto *row = findItem(sidebar, [](QQuickItem *i) { return i->isVisible() && i->activeFocusOnTab(); });
        QVERIFY(row);
        row->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(row->hasActiveFocus());
        pressKey(ui.window, Qt::Key_I);
        QTRY_VERIFY(ui.backend->info()->isOpen() && !sidebar->isVisible());
        settle(ui.window);
        QVERIFY(!sidebar->isAncestorOf(ui.window->activeFocusItem())); // the keys are not with what is hidden
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        QVERIFY(tilesFit() && named(ui.root, "showSidebarButton")->isVisible());
        QVERIFY(ui.snapshot("info-only"));
        pressChar(ui.window, 'S');
        QTRY_VERIFY(!ui.backend->info()->isOpen() && sidebar->isVisible());
        pressKey(ui.window, Qt::Key_I);
        QTRY_VERIFY(ui.backend->info()->isOpen() && !sidebar->isVisible());
        click(ui.window, named(ui.root, "showSidebarButton"));
        QTRY_VERIFY(!ui.backend->info()->isOpen() && sidebar->isVisible());
        pressChar(ui.window, 'S'); // closed before the panel opens, S still takes one press
        QTRY_VERIFY(!sidebar->isVisible());
        pressKey(ui.window, Qt::Key_I);
        QTRY_VERIFY(ui.backend->info()->isOpen());
        pressChar(ui.window, 'S');
        QTRY_VERIFY(!ui.backend->info()->isOpen() && sidebar->isVisible());
        pressKey(ui.window, Qt::Key_I);
        QTRY_VERIFY(!sidebar->isVisible());

        ui.window->resize(1280, 800); // room for all three
        QTRY_COMPARE(sidebar->width(), 360.0);
        QVERIFY(sidebar->isVisible() && ui.backend->info()->isOpen());
        settle(ui.window);
        QCOMPARE(sidebar->width(), 360.0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void exportDialogAndAlbumRightClick_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QSize>("size");
        QTest::newRow("dark-en") << "en" << false << QSize(1280, 800);
        QTest::newRow("light-ar-minimum") << "ar" << true << QSize(720, 480);
    }

    // Export dialog (JPEG/PNG/TIFF/PDF/Original + EXIF/location privacy toggles) and sidebar
    // album right-click Export Album… (for both My Albums and Shared Albums).
    void exportDialogAndAlbumRightClick() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, size);

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        const QByteArray extraSql =
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES"
            " ('icloud', 'TRIP', 'sel-000'),"
            " ('icloud', 'TRIP', 'sel-001');"
            "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum, thumb_checksum) VALUES"
            " ('icloud_shared', 'sh-m0', 'SH_001.jpg', 'image', 96, 72, 'sh-orig-0', 'sh-thumb-0');"
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, tz_offset_sec, local_day, added_epoch_ms)"
            " VALUES ('icloud_shared', 'sh-0', 'SharedStream:SH1', 'sh-m0', 1765000000000, 0, 20261209, 1765000000000);"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud_shared', 'SH1', 'sh-0');";
        openWithAlbums(ui, "export-dialog-" + QString::fromLatin1(QTest::currentDataTag()), language, true, {1280, 800}, light, 6, extraSql);
        if (QTest::currentTestFailed())
            return;
        // Seed cached original for the shared album item too.
        {
            chitra::CatalogDb db(ui.dir.filePath("data/catalog.db"));
            QVERIFY(db.openExisting());
            chitra::CacheManager cache(&db, ui.dir.filePath("cache"));
            QImage img(96, 72, QImage::Format_RGB32);
            img.fill(QColor(30, 160, 90));
            QByteArray bytes;
            QBuffer buf(&bytes);
            buf.open(QIODevice::WriteOnly);
            img.save(&buf, "JPEG", 90);
            QVERIFY(!cache.storeBytes("sh-orig-0", chitra::CacheTier::Original, "jpg", bytes).isEmpty());
        }
        // Refresh albums so itemCounts reflect the seeded memberships.
        ui.backend->refreshNow();
        QTRY_VERIFY(albumRow(ui, "TRIP") && mapProperty(albumRow(ui, "TRIP"), "modelData").value("itemCount").toInt() == 2);
        QTRY_VERIFY(sharedRow(ui, "SH1") && mapProperty(sharedRow(ui, "SH1"), "modelData").value("itemCount").toInt() == 1);

        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        settle(ui.window);

        auto *dialog = ui.window->findChild<QObject *>("exportDialog");
        QVERIFY(dialog != nullptr);
        QVERIFY(ui.window->property("exportSheet").value<QObject *>() == nullptr); // lazy: zero cost until opened

        // 1. Open via Ctrl+S; verify defaults (JPEG, metadata ON, location ON) and fits inside window.
        click(ui.window, ui.visibleTile("icloud|sel-000"));
        pressKey(ui.window, Qt::Key_S, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle(ui.window);
        auto *sheet = named(ui.root, "exportSheet");
        auto *confirmBtn = named(ui.root, "exportConfirmButton");
        auto *cancelBtn = named(ui.root, "exportCancelButton");
        QVERIFY(sheet && confirmBtn && cancelBtn);
        QVERIFY(confirmBtn->hasActiveFocus());
        // Dialog and footer buttons must fit completely inside the window even at 720x480 Arabic RTL.
        const QRectF winRect(0, 0, ui.root->width(), ui.root->height());
        QVERIFY2(winRect.contains(sceneRect(confirmBtn)), "Confirm button clipped outside window");
        QVERIFY2(winRect.contains(sceneRect(cancelBtn)), "Cancel button clipped outside window");
        QVERIFY(named(ui.root, "exportQualitySection")->isVisible());
        QVERIFY(named(ui.root, "exportSizeSection")->isVisible());
        QVERIFY(named(ui.root, "exportPrivacySection")->isVisible());
        QVERIFY(named(ui.root, "exportIncludeLocationRow")->isVisible());
        QVERIFY(!named(ui.root, "exportPdfSection")->isVisible());
        QCOMPARE(ui.backend->exporter()->includeMetadata(), true);
        QCOMPARE(ui.backend->exporter()->includeLocation(), true);
        QVERIFY(ui.snapshot("jpeg"));

        // Keyboard round the dialog, both ways: an option that takes focus is scrolled into view.
        if (size.height() == 480) {
            auto *options = named(ui.root, "exportOptionsFlick");
            QVERIFY(options);
            QVERIFY(options->property("contentHeight").toReal() > options->height());
            for (const bool back : {false, true}) {
                int visited = 0;
                int scrolls = 0;
                do {
                    const qreal before = options->property("contentY").toReal();
                    if (back)
                        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
                    else
                        pressKey(ui.window, Qt::Key_Tab);
                    settle(ui.window);
                    QQuickItem *focused = ui.window->activeFocusItem();
                    QVERIFY(focused);
                    QQuickItem *ancestor = focused;
                    while (ancestor && ancestor != options)
                        ancestor = ancestor->parentItem();
                    if (ancestor) {
                        const QRectF place = focused->mapRectToItem(options, focused->boundingRect());
                        QVERIFY2(QRectF(0, 0, options->width(), options->height()).adjusted(-0.5, -0.5, 0.5, 0.5).contains(place),
                                 qPrintable(QString("%1 at %2..%3 of %4").arg(focused->objectName())
                                                .arg(place.top()).arg(place.bottom()).arg(options->height())));
                        ++visited;
                    }
                    if (!qFuzzyCompare(1 + before, 1 + options->property("contentY").toReal()))
                        ++scrolls;
                    QVERIFY2(visited < 40, "focus never came back to Export");
                } while (!confirmBtn->hasActiveFocus());
                QVERIFY(visited >= 10); // formats, quality, sizes and the privacy toggles
                QVERIFY(scrolls > 0);
            }
        }

        click(ui.window, named(ui.root, "exportSize_640"));
        QCOMPARE(ui.backend->exporter()->maxEdgePx(), 640);
        QVERIFY(named(ui.root, "exportSize_640")->property("chosen").toBool());
        QVERIFY(ui.snapshot("small"));
        click(ui.window, named(ui.root, "exportSize_0"));
        QCOMPARE(ui.backend->exporter()->maxEdgePx(), 0);

        // 2. Switch format -> TIFF (hides quality, keeps size & privacy), then PDF (shows page size, hides location).
        click(ui.window, named(ui.root, "exportFormat_tiff"));
        QTRY_VERIFY(!named(ui.root, "exportQualitySection")->isVisible());
        QVERIFY(named(ui.root, "exportPrivacySection")->isVisible());
        click(ui.window, named(ui.root, "exportFormat_pdf"));
        QTRY_VERIFY(named(ui.root, "exportPdfSection")->isVisible());
        QVERIFY(!named(ui.root, "exportIncludeLocationRow")->isVisible());
        QVERIFY(ui.snapshot("pdf"));

        // 3. Toggle privacy options & verify disabling metadata disables location toggle.
        click(ui.window, named(ui.root, "exportFormat_jpeg"));
        // At minimum 720x480 height, scroll the options flickable so the privacy toggles are in view.
        auto *optionsFlick = named(ui.root, "exportOptionsFlick");
        QVERIFY(optionsFlick);
        if (optionsFlick->property("contentHeight").toReal() > optionsFlick->height()) {
            optionsFlick->setProperty("contentY",
                                      optionsFlick->property("contentHeight").toReal() - optionsFlick->height());
            settle(ui.window);
        }
        QTRY_VERIFY(named(ui.root, "exportIncludeLocationToggle")->isEnabled());
        click(ui.window, named(ui.root, "exportIncludeMetadataToggle"));
        QTRY_VERIFY(!ui.backend->exporter()->includeMetadata());
        QVERIFY(!named(ui.root, "exportIncludeLocationToggle")->isEnabled());
        click(ui.window, named(ui.root, "exportIncludeMetadataToggle"));
        QTRY_VERIFY(ui.backend->exporter()->includeMetadata());
        QVERIFY(named(ui.root, "exportIncludeLocationToggle")->isEnabled());

        // Escape cancels and returns focus to visible library content.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());

        // Helper: scroll sidebarScroll so the target album row sits inside the visible sidebar viewport at 720x480.
        auto *sidebarScroll = named(ui.root, "sidebarScroll");
        QVERIFY(sidebarScroll);
        const auto revealInSidebar = [&](QQuickItem *row) {
            QVERIFY(row);
            const qreal maxY = qMax<qreal>(0, sidebarScroll->property("contentHeight").toReal() - sidebarScroll->height());
            const QPointF inScroll = row->mapToItem(sidebarScroll, QPointF(0, 0));
            const qreal curY = sidebarScroll->property("contentY").toReal();
            if (inScroll.y() < 0) {
                sidebarScroll->setProperty("contentY", qMax<qreal>(0, curY + inScroll.y()));
                settle(ui.window);
            } else if (inScroll.y() + row->height() > sidebarScroll->height()) {
                sidebarScroll->setProperty("contentY", qMin<qreal>(maxY, curY + inScroll.y() + row->height() - sidebarScroll->height() + 8));
                settle(ui.window);
            }
            QVERIFY(inViewport(row, sidebarScroll));
        };

        // 4. Right-click user album in sidebar -> Export Album… -> combined 2-page PDF!
        revealInSidebar(albumRow(ui, "TRIP"));
        rightClick(ui.window, albumRow(ui, "TRIP"));
        QTRY_VERIFY(albumMenu(ui)->property("opened").toBool());
        settle(ui.window);
        QVERIFY(named(ui.root, "contextMenuItem_exportAlbum"));
        click(ui.window, named(ui.root, "contextMenuItem_exportAlbum"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle(ui.window);
        QCOMPARE(ui.backend->exporter()->photoCount(), 2);
        click(ui.window, named(ui.root, "exportFormat_pdf"));
        QTRY_VERIFY(named(ui.root, "exportPdfCombineRow")->isVisible());
        const QString albumPdf = ui.dir.filePath("Trip.pdf");
        ui.picker.enqueueSaveFile(albumPdf);
        click(ui.window, named(ui.root, "exportConfirmButton"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_VERIFY(QFileInfo::exists(albumPdf));
        const QByteArray pdfBytes = fixtures::readFile(albumPdf);
        QVERIFY(pdfBytes.startsWith("%PDF-1.4\n"));
        QVERIFY(pdfBytes.contains("/Count 2"));
        // Each page holds its photo's pixels, in the album's order.
        qsizetype at = 0;
        for (int page = 0; page < 2; ++page) {
            at = pdfBytes.indexOf("/DCTDecode /Length ", at);
            QVERIFY(at >= 0);
            at += qstrlen("/DCTDecode /Length ");
            const qsizetype length = pdfBytes.mid(at, pdfBytes.indexOf(' ', at) - at).toLongLong();
            const qsizetype start = pdfBytes.indexOf("stream\n", at) + qstrlen("stream\n");
            const QImage image = QImage::fromData(pdfBytes.mid(start, length), "JPEG");
            QCOMPARE(image.size(), QSize(96, 72));
            const QColor got = image.pixelColor(48, 36);
            const QColor want = QColor::fromHsv(page * 9, 200, 200); // sel-000, then sel-001
            QVERIFY2(qAbs(got.red() - want.red()) < 8 && qAbs(got.green() - want.green()) < 8
                         && qAbs(got.blue() - want.blue()) < 8,
                     qPrintable(QString("page %1 is %2, not %3").arg(page).arg(got.name(), want.name())));
            at = start + length;
        }

        // 5. Right-click Shared Album in sidebar -> Export Album… (only exportAlbum, no delete/add!).
        revealInSidebar(sharedRow(ui, "SH1"));
        rightClick(ui.window, sharedRow(ui, "SH1"));
        QTRY_VERIFY(albumMenu(ui)->property("opened").toBool());
        settle(ui.window);
        QVERIFY(named(ui.root, "contextMenuItem_exportAlbum"));
        QVERIFY(!named(ui.root, "contextMenuItem_deleteAlbum"));
        QVERIFY(!named(ui.root, "contextMenuItem_addPhotos"));
        click(ui.window, named(ui.root, "contextMenuItem_exportAlbum"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle(ui.window);
        click(ui.window, named(ui.root, "exportFormat_tiff"));
        const QString sharedTiff = ui.dir.filePath("shared.tiff");
        ui.picker.enqueueSaveFile(sharedTiff);
        click(ui.window, named(ui.root, "exportConfirmButton"));
        QTRY_VERIFY(QFileInfo::exists(sharedTiff));
        QCOMPARE(QImage(sharedTiff).size(), QSize(96, 72));

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A source's name is shown as it is stored, never as markup.
    void aSourcesNameIsPlainText() {
        UiHarness ui;
        const QString name = "<b>Attic</b> <img src='x'>";
        QVERIFY(ui.init("source-name", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT INTO sources (source_id, kind, label) VALUES ('attic', 'folder', '"
                                            + QString(name).replace("'", "''").toUtf8() + "');");
        }));
        auto *list = named(ui.root, "sourcesList");
        QTRY_VERIFY(list && list->isVisible());
        QQuickItem *label = nullptr;
        QTRY_VERIFY((label = findItem(list, [&](QQuickItem *item) { return item->property("textFormat").isValid()
                                                                        && item->property("text").toString() == name; })));
        QCOMPARE(label->property("textFormat").toInt(), int(Qt::PlainText));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS_IN_PARTS(LibraryUiTests, 2)

#include "ui_tests_library.moc"
