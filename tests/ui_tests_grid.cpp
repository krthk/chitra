// Click-through UI tests: grid. Run with `chitra_ui_tests GridUiTests [testFunction...]`.
#include "albumpicker.h"
#include "gridlayout.h"
#include "infopanel.h"
#include "thumbimageprovider.h"
#include "ui_test_support.h"
#include "thumbnailcap.h"

#include <QUrlQuery>
#include <cmath>
#include <atomic>
#include <QSemaphore>
#include <QQuickImageProvider>

// seedMultiYearCatalog's months, green, without December 2021, but March 2019 has 600 photos on 20 days: red ones, and "big-400" blue.
static bool seedBigMonthCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    const QDir root(rootDir);
    const QString green = root.filePath("green.png"), red = root.filePath("red.png"), blue = root.filePath("blue.png");
    if (!addICloudSource(db) || !saveSolidPng(green, QColor("#208050")) || !saveSolidPng(red, QColor("#d02040"))
        || !saveSolidPng(blue, QColor("#2040d0")))
        return false;
    QVector<chitra::LightAsset> assets;
    QHash<QString, QString> files;
    for (QDate month(2018, 1, 15); month <= QDate(2026, 12, 15); month = month.addMonths(1)) {
        if (month != QDate(2019, 3, 15) && month != QDate(2021, 12, 15))
            addMonth(assets, files, month, 6, green);
    }
    for (int i = 0; i < 600; ++i) {
        assets.push_back(photo(QStringLiteral("big-%1").arg(i), QDate(2019, 3, 25).addDays(-(i / 30)), i));
        files.insert(assets.last().assetId, i == 400 ? blue : red);
    }
    return fixtures::seedAssets(db, "icloud", assets, files);
}

// F0.8c fixture: 4 iCloud photos from Nov 2026 (green cached thumbnails) and 4 from
// Jun 2015 (blue cached thumbnails), with a tiny thumbnail cap in settings.ini. The cap
// is applied here, before the window exists, so 2015's thumbnails are already gone
// when tiles first ask for them; the newest year stays whatever the cap.
static bool seedCappedICloud(const QString &dataDir, const QString &rootDir) {
    const QString dbPath = QDir(dataDir).filePath("catalog.db");
    const QString cacheDir = QDir(rootDir).filePath("cache");
    QStringList oldThumbs;
    {
        chitra::CatalogDb db(dbPath);
        if (!addICloudSource(db))
            return false;
        chitra::CacheManager cache(&db, cacheDir);
        QVector<chitra::LightAsset> assets;
        for (const auto &[prefix, day, color] : {std::tuple{QString("new"), QDate(2026, 11, 15), QColor("#208050")},
                                                 std::tuple{QString("old"), QDate(2015, 6, 15), QColor("#2050d0")}}) {
            const QByteArray png = solidPngBytes(color, 96, 72);
            for (int i = 0; i < 4; ++i) {
                chitra::LightAsset a = photo(QString("%1-%2").arg(prefix).arg(i), day, i);
                a.filename = a.assetId + ".HEIC";
                a.thumbChecksum = "t-" + a.assetId;
                assets.push_back(a);
                const QString path = cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png);
                if (path.isEmpty())
                    return false;
                if (prefix == "old")
                    oldThumbs << path;
            }
        }
        if (!fixtures::seedAssets(db, "icloud", assets))
            return false;
    }
    QSettings settings(QDir(dataDir).filePath("settings.ini"), QSettings::IniFormat);
    settings.setValue("cache/limit_gb", "0.00000001"); // ~10 bytes: only the newest year's thumbnails stay
    settings.sync();
    const auto result = chitra::ThumbnailCap::enforce(dbPath, cacheDir, 1);
    if (result.evicted != 4)
        return false;
    for (const QString &path : oldThumbs)
        if (QFileInfo::exists(path))
            return false;
    return true;
}

// Banded pictures by name; "held" ones don't load before release().
class BandedProvider : public QQuickImageProvider {
public:
    BandedProvider() : QQuickImageProvider(QQuickImageProvider::Image, ForceAsynchronousImageLoading) {}
    QImage requestImage(const QString &id, QSize *size, const QSize &) override {
        ++requests;
        if (id.startsWith("held"))
            gate.tryAcquire(1, 30000);
        QTemporaryDir dir;
        const QSize pixels = id.endsWith("tall") ? QSize(100, 400) : QSize(400, 100);
        chitra_test::bandedPicture(dir.filePath("p.png"), pixels);
        const QImage image(dir.filePath("p.png"));
        if (size)
            *size = image.size();
        return image;
    }
    std::atomic<int> requests{0};
    QSemaphore gate;
};

class GridUiTests : public UiTestBase {
    Q_OBJECT

private slots:
    // #535: "photos" only where there can be no video.
    void headerCountsItemsWhereVideosCanBe() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("header-count", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaVideo)
                                            + " WHERE asset_id IN ('2019-03-0', '2019-03-1');"
                                              "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaPanorama)
                                            + " WHERE asset_id = '2020-01-0';");
        }));
        const auto header = [&] { return named(ui.root, "photoCountLabel")->property("text").toString(); };
        QTRY_COMPARE(header(), QString("648 items"));
        click(ui.window, named(ui.root, "mediaTypesHeading")); // folded until opened (Q46)
        QTRY_VERIFY(named(ui.root, "mediaType_videos")->isVisible());
        click(ui.window, named(ui.root, "mediaType_videos"));
        QCOMPARE(ui.backend->activeView(), QString("videos"));
        QTRY_COMPARE(header(), QString("2 items"));
        ui.snapshot("videos");
        click(ui.window, named(ui.root, "mediaType_panoramas"));
        QTRY_COMPARE(header(), QString("1 photo"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #550: the Years and Months cards and the rail callout use the header's word.
    void cardsAndRailCountItemsWhereVideosCanBe() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("card-count", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaVideo)
                                            + " WHERE asset_id IN ('2019-03-0', '2019-03-1');"
                                              "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaPanorama)
                                            + " WHERE asset_id IN ('2020-01-0', '2021-01-0');"); // two months, so the rail shows
        }));
        const auto countIn = [&](const QString &parent, const QString &label) {
            auto *item = named(ui.root, parent);
            auto *count = item ? named(item, label) : nullptr;
            return count ? count->property("text").toString() : QString();
        };
        const auto hoveredCount = [&](int year) {
            auto *rail = named(ui.root, "scrubberRail");
            auto *band = named(rail, QStringLiteral("timelineYear_%1").arg(year));
            if (!band)
                return QString();
            settle(ui.window);
            QTest::mouseMove(ui.window, QPoint(ui.window->width() / 2, ui.window->height() / 2));
            rail->setProperty("calloutMeta", QString());
            QTest::mouseMove(ui.window,
                             band->mapToScene(QPointF(band->width() / 2, band->height() / 2)).toPoint());
            (void)QTest::qWaitFor([&] { return !rail->property("calloutMeta").toString().isEmpty(); });
            return rail->property("calloutMeta").toString();
        };

        click(ui.window, named(ui.root, "granularity_years"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        click(ui.window, named(ui.root, "timelineYear_2019"));
        QTRY_VERIFY(named(ui.root, "yearCard_2019")
                    && inViewport(named(ui.root, "yearCard_2019"), named(ui.root, "yearsList")));
        QTRY_COMPARE(countIn("yearCard_2019", "yearCardCount"), QString("72 items"));
        QCOMPARE(hoveredCount(2019), QString("72 items"));

        click(ui.window, named(ui.root, "yearCard_2019"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_COMPARE(countIn("monthCard_2019_3", "monthCardCount"), QString("6 items"));
        QTRY_COMPARE(countIn("monthsList", "monthRowCount_2019"), QString("72 items"));

        // A view that can't hold videos still says "photos".
        click(ui.window, named(ui.root, "mediaTypesHeading"));
        QTRY_VERIFY(named(ui.root, "mediaType_panoramas")->isVisible());
        click(ui.window, named(ui.root, "mediaType_panoramas"));
        QTRY_COMPARE(ui.backend->activeView(), QString("panoramas"));
        click(ui.window, named(ui.root, "granularity_years"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        QTRY_COMPARE(countIn("yearCard_2020", "yearCardCount"), QString("1 photo"));
        QCOMPARE(hoveredCount(2020), QString("1 photo"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q46: Media Types and Utilities fold to a row each. The open view's row stays, so the
    // sidebar says where you are, and what is open is remembered.
    void sidebarSectionsFoldAroundTheOpenView() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("sidebar-fold", "en", false, [](const QString &dataDir, const QString &rootDir) {
            if (!seedMultiYearCatalog(dataDir, rootDir))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            for (int i = 0; i < 10; ++i) // enough for the sidebar to scroll at 480px
                db.upsertAlbum({"icloud", QStringLiteral("alb-%1").arg(i), "PrimarySync", "album",
                                QStringLiteral("Album %1").arg(i), "", i, true, "", 0});
            return execCatalog(dataDir, "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaPanorama | chitra::MediaScreenshot)
                                            + " WHERE asset_id = '2019-03-1';"
                                              "UPDATE assets SET has_adjustments = 1 WHERE asset_id = '2020-01-0';");
        }));
        auto *media = named(ui.root, "mediaTypesHeading");
        auto *utilities = named(ui.root, "utilitiesHeading");
        auto *albums = named(ui.root, "myAlbumsHeading");
        auto *panoramas = named(ui.root, "mediaType_panoramas");
        auto *screenshots = named(ui.root, "mediaType_screenshots");
        auto *edited = named(ui.root, "navEdited");
        QTRY_VERIFY(media->isVisible() && utilities->isVisible() && albums->isVisible());
        QCOMPARE(media->property("count").toInt(), 2);
        QCOMPARE(utilities->property("count").toInt(), 1);
        QVERIFY(!panoramas->isVisible() && !screenshots->isVisible() && !edited->isVisible());
        const auto albumsTop = [&] {
            settle(ui.window);
            return albums->mapToScene(QPointF()).y();
        };
        const qreal folded = albumsTop();

        click(ui.window, media);
        QTRY_VERIFY(panoramas->isVisible() && screenshots->isVisible());
        QVERIFY(!edited->isVisible());
        QVERIFY(albumsTop() > folded + 2 * panoramas->height());
        QVERIFY(QAccessible::queryAccessibleInterface(media)->state().expanded);
        click(ui.window, panoramas);
        QCOMPARE(ui.backend->activeView(), QString("panoramas"));

        // Folded while a view inside is open: exactly that row stays, and still works.
        click(ui.window, media);
        QTRY_VERIFY(!screenshots->isVisible());
        QVERIFY(panoramas->isVisible());
        QVERIFY(!QAccessible::queryAccessibleInterface(media)->state().expanded);
        click(ui.window, named(ui.root, "navAll"));
        QTRY_VERIFY(!panoramas->isVisible());
        QTRY_COMPARE(albumsTop(), folded);

        // The keyboard: Return opens and closes a heading, Tab passes hidden rows by.
        media->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(utilities->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(edited->isVisible());
        QVERIFY(!ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(edited->hasActiveFocus());

        // Folding a section takes the focus off the row it hides.
        click(ui.window, utilities);
        QTRY_VERIFY(!edited->isVisible());
        QVERIFY(named(ui.root, "gridArea")->hasActiveFocus());

        click(ui.window, utilities);
        QTRY_VERIFY(edited->isVisible());
        click(ui.window, edited);
        QCOMPARE(ui.backend->activeView(), QString("edited"));
        click(ui.window, utilities);
        settle(ui.window);
        QVERIFY(edited->isVisible());

        // A section opening below the top of the sidebar doesn't move it.
        ui.window->resize(QSize(900, 480));
        QTRY_COMPARE(ui.window->size(), QSize(900, 480));
        auto *scroll = named(ui.root, "sidebarScroll");
        settle(ui.window);
        scroll->setProperty("contentY", 30);
        QVERIFY(inViewport(media, scroll));
        const qreal height = scroll->property("contentHeight").toReal();
        QVERIFY(height > scroll->height());
        click(ui.window, media);
        QTRY_VERIFY(scroll->property("contentHeight").toReal() > height);
        QCOMPARE(scroll->property("contentY").toReal(), 30.0);

        const auto saved = [&ui](const char *key) { // written off the GUI thread
            return QSettings(ui.dir.filePath("data/settings.ini"), QSettings::IniFormat).value(QLatin1String(key)).toString();
        };
        QTRY_COMPARE(saved("ui/media_types_open"), QString("true"));
        QTRY_COMPARE(saved("ui/utilities_open"), QString("false"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The next start opens what was left open.
    void sidebarSectionsStayOpenAcrossStarts() {
        UiHarness ui;
        QVERIFY(ui.init("sidebar-remembered", "en", false, [](const QString &dataDir, const QString &rootDir) {
            QSettings(QDir(dataDir).filePath("settings.ini"), QSettings::IniFormat).setValue("ui/utilities_open", true);
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET has_adjustments = 1, media_kinds = "
                                            + QByteArray::number(chitra::MediaPanorama)
                                            + " WHERE asset_id = '2020-01-0';");
        }));
        QTRY_VERIFY(named(ui.root, "navEdited")->isVisible());
        QVERIFY(named(ui.root, "mediaTypesHeading")->isVisible());
        QVERIFY(!named(ui.root, "mediaType_panoramas")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q46: the Sources section only shows once there is something to choose between.
    void sourcesShowOnlyWithASecondSource() {
        UiHarness ui;
        QVERIFY(ui.init("sidebar-sources", "en", false, seedMultiYearCatalog));
        auto *heading = named(ui.root, "sourcesHeading");
        auto *list = named(ui.root, "sourcesList");
        QTRY_COMPARE(ui.backend->sources().size(), 1);
        QVERIFY(!heading->isVisible() && !list->isVisible());

        chitra::CatalogDb db(ui.dir.filePath("data/catalog.db"));
        QVERIFY(db.open());
        QVERIFY(db.upsertSource({"other", "other", "Other Source", "{}", 0, 0}));
        ui.backend->setView("favorites");
        ui.backend->setView("all");
        QTRY_COMPARE(ui.backend->sources().size(), 2);
        QTRY_VERIFY(heading->isVisible() && list->isVisible() && list->height() > 60);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q46: the album order sits at the end of the first album heading there is.
    void albumSortSitsOnTheAlbumHeading_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("userAlbums");
        QTest::newRow("en") << "en" << true;
        QTest::newRow("de") << "de" << true;
        QTest::newRow("ru") << "ru" << true;
        QTest::newRow("ar") << "ar" << true;
        QTest::newRow("shared-only") << "en" << false;
    }

    void albumSortSitsOnTheAlbumHeading() {
        QFETCH(QString, language);
        QFETCH(bool, userAlbums);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("album-sort-heading", language, false, [userAlbums](const QString &dataDir, const QString &rootDir) {
            if (!seedMultiYearCatalog(dataDir, rootDir))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}))
                return false;
            db.upsertAlbum({"icloud_shared", "sh", "SharedStream:sh", "shared", "Shared", "", 0, true, "", 0});
            if (userAlbums)
                db.upsertAlbum({"icloud", "alb", "PrimarySync", "album", "Mine", "", 0, true, "", 0});
            return true;
        }));
        auto *heading = named(ui.root, userAlbums ? "myAlbumsHeading" : "sharedAlbumsHeading");
        auto *combo = named(ui.root, "albumSortCombo");
        auto *scroll = named(ui.root, "sidebarScroll");
        QTRY_VERIFY(heading->isVisible() && combo->isVisible());
        QCOMPARE(named(ui.root, "myAlbumsHeading")->isVisible(), userAlbums);
        settle(ui.window);
        const QRectF label = heading->mapRectToItem(scroll, QRectF(0, 0, heading->width(), heading->height()));
        const QRectF sort = combo->mapRectToItem(scroll, QRectF(0, 0, combo->width(), combo->height()));
        QVERIFY(sort.top() < label.bottom() && sort.bottom() > label.top()); // one line
        QVERIFY(heading->width() >= heading->implicitWidth());               // the heading keeps its text
        QVERIFY(sort.width() >= 40 && sort.left() >= 0 && sort.right() <= scroll->width());
        if (language == "ar") // mirrored: the order is at the left
            QVERIFY(sort.right() <= label.left() && sort.left() < 2);
        else
            QVERIFY(sort.left() >= label.right() && sort.right() > scroll->width() - 2);

        auto *popup = combo->property("popup").value<QObject *>();
        click(ui.window, combo);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "albumSortOption_name_desc"));
        auto *option = named(ui.root, "albumSortOption_name_desc");
        settle(ui.window);
        const QRectF entry = option->mapRectToScene(QRectF(0, 0, option->width(), option->height()));
        QVERIFY(entry.left() >= 0 && entry.right() <= ui.window->width() && entry.bottom() <= ui.window->height());
        QVERIFY(ui.snapshot("album-sort-menu"));
        click(ui.window, option);
        QTRY_COMPARE(ui.backend->albumSortOrder(), QString("name_desc"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void scrubberViewportAndReflow() {
        QFETCH(QString, language);
        QFETCH(bool, light);

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        QCOMPARE(ui.theme->light(), light);
        QCOMPARE(QGuiApplication::layoutDirection(), language == "ar" ? Qt::RightToLeft : Qt::LeftToRight);
        QCOMPARE(ui.backend->totalCount(), 648);
        ui.verifyGpuIfRequired();

        auto *grid = named(ui.root, "gridList");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(grid && gridArea);

        auto verifyMarchJump = [&](const QString &shotSuffix) {
            auto *marchItem = ui.scrollScrubberToMonth(2019, 3);
            QVERIFY2(marchItem != nullptr, "Could not scroll scrubber rail to March 2019");
            click(ui.window, marchItem);
            ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 red");
            QTRY_VERIFY(ui.findMonthDelegate(2019, 3) && ui.findMonthDelegate(2019, 3)->property("isActiveMonth").toBool());
            QVERIFY(ui.snapshot(shotSuffix));

            // Wheel away so the next jump proves it actually scrolls again.
            const qreal before = grid->property("contentY").toReal();
            wheel(ui.window, grid, 360);
            QTRY_VERIFY(grid->property("contentY").toReal() < before);
            QTRY_VERIFY(!grid->property("moving").toBool());
        };

        if (isOffscreenPlatform()) {
            for (const QSize size : {QSize(1400, 900), QSize(760, 540), QSize(1120, 740)}) {
                QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
                ui.window->resize(size);
                ui.window->update();
                QVERIFY(rendered.wait(2000));
                QTRY_COMPARE(ui.window->size(), size);
                verifyMarchJump(QString("march-%1x%2").arg(size.width()).arg(size.height()));
            }
        } else {
            // Tiling Wayland compositors (e.g. Hyprland) own window geometry; verify scrubber jump
            // at native compositor geometry AND after sidebar collapse reflows column count.
            verifyMarchJump(QString("march-wayland-%1x%2").arg(ui.window->width()).arg(ui.window->height()));
            const int colsOpen = gridArea->property("computedColumns").toInt();
            pressChar(ui.window, 'S');
            QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
            QTRY_VERIFY(gridArea->property("computedColumns").toInt() >= colsOpen);
            verifyMarchJump(QString("march-wayland-nosidebar"));
            pressChar(ui.window, 'S');
            QTRY_VERIFY(named(ui.root, "sidebar")->isVisible());
        }

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }


    // F0.8: a column change keeps the grid's rows (no model reset), the photo at the top of
    // the viewport and the focused photo in view, and the selection on its photos. At the
    // top of the library it stays at the top.
    // A catalog change leaves the grid where the user was, in both views that show it.
    void catalogChangesKeepTheScrollPosition_data() {
        QTest::addColumn<QString>("view");
        QTest::addColumn<QString>("change");
        for (const char *view : {"days", "all"})
            for (const char *change : {"delete", "delete-in-viewer", "delete-last-of-day", "sync-newer", "sync-newer-at-top"})
                QTest::addRow("%s-%s", view, change) << QString(view) << QString(change);
    }
    void catalogChangesKeepTheScrollPosition() {
        QFETCH(QString, view);
        QFETCH(QString, change);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const bool lastOfDay = change == "delete-last-of-day";
        auto seed = [lastOfDay](const QString &data, const QString &root) {
            return seedMultiYearCatalog(data, root)
                && (!lastOfDay || execCatalog(data, "UPDATE assets SET is_deleted = 1 WHERE asset_id LIKE '2022-03-%' "
                                                    "AND asset_id <> '2022-03-3';"));
        };
        const bool deletes = change.startsWith("delete");
        QVERIFY(ui.init(QStringLiteral("keep-scroll-%1-%2").arg(view, change), "en", false, seed,
                        deletes ? script : catalogBatchSidecar(ui.dir.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(!deletes || ui.backend->canDelete());
        auto *model = ui.backend->rowModel();
        const int total = ui.backend->totalCount();
        ui.backend->setGridGranularity(view);
        auto *grid = named(ui.root, "gridList");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(grid && gridArea);
        settle(ui.window);

        // Several rows' worth, so a view that kept its pixel offset shows other photos.
        auto syncNewer = [&] {
            for (int i = 0; i < 60; ++i)
                if (!addNewestPhoto(ui.dir.filePath("data"), "new-" + QByteArray::number(i), 16 + i / 20, 3000))
                    return false;
            ui.backend->refreshNow();
            return QTest::qWaitFor([&] { return ui.backend->totalCount() == total + 60; }, 5000);
        };
        if (change == "sync-newer-at-top") { // at the top, the newest photos come into view
            QVERIFY(grid->property("atYBeginning").toBool());
            QVERIFY(syncNewer());
            settle(ui.window);
            QTRY_VERIFY(ui.visibleTile(model->compositeKeyAt(0)));
            QVERIFY(model->compositeKeyAt(0).startsWith("icloud|new-"));
            QVERIFY(grid->property("atYBeginning").toBool());
            return;
        }

        // April 2022 at the top of the viewport; March, whose photo goes, comes right after it.
        QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYearMonth", Q_ARG(QVariant, 2022), Q_ARG(QVariant, 4),
                                          Q_ARG(QVariant, QString())));
        const QString anchorKey = "icloud|2022-04-5", goneKey = "icloud|2022-03-3";
        QTRY_VERIFY(ui.visibleTile(anchorKey) && ui.visibleTile(goneKey));
        settle(ui.window);
        QVERIFY(!grid->property("atYBeginning").toBool());
        QVERIFY(!grid->property("atYEnd").toBool());
        auto anchorY = [&] {
            auto *tile = ui.visibleTile(anchorKey);
            return tile ? tile->mapToItem(grid, QPointF(0, 0)).y() : -1.0;
        };
        const qreal before = anchorY();
        const qreal rowHeight = ui.visibleTile(anchorKey)->height() + grid->property("spacing").toReal();
        QSignalSpy resets(model, &QAbstractItemModel::modelReset);

        if (change == "sync-newer") {
            QVERIFY(syncNewer());
        } else {
            click(ui.window, ui.visibleTile(goneKey));
            QTRY_COMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), goneKey);
            if (change == "delete-in-viewer") {
                ui.backend->openViewer(ui.backend->focusedIndex());
                QTRY_VERIFY(ui.backend->viewerOpen());
            }
            pressKey(ui.window, Qt::Key_Delete);
            auto *dialog = ui.window->findChild<QObject *>("deleteDialog");
            QVERIFY(dialog);
            QTRY_VERIFY(dialog->property("opened").toBool());
            click(ui.window, named(ui.root, "deleteConfirmButton"));
            QTRY_COMPARE(ui.backend->totalCount(), total - 1);
            QCOMPARE(model->indexForKey(goneKey), -1);
            if (change == "delete-in-viewer") {
                ui.backend->closeViewer();
                QTRY_VERIFY(!ui.backend->viewerOpen());
            }
        }
        settle(ui.window);
        QTRY_VERIFY2(ui.visibleTile(anchorKey), "the photos on screen were scrolled away");
        // Photos added above shift the tiles along their rows in All, so by a row at most.
        const qreal allowed = view == "all" && change == "sync-newer" ? rowHeight : 0;
        QVERIFY2(qAbs(anchorY() - before) <= allowed + 0.5,
                 qPrintable(QString("moved from y=%1 to y=%2").arg(before).arg(anchorY())));
        QCOMPARE(resets.count(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #422: the same for the Years and Months cards.
    void catalogChangesKeepTheCardsInPlace_data() {
        QTest::addColumn<QString>("view");
        QTest::addColumn<bool>("newYear");
        QTest::addColumn<bool>("atTop");
        for (const char *view : {"years", "months"}) {
            QTest::addRow("%s-same-cards", view) << QString(view) << false << false;
            QTest::addRow("%s-new-year", view) << QString(view) << true << false;
            QTest::addRow("%s-same-cards-at-top", view) << QString(view) << false << true;
            QTest::addRow("%s-new-year-at-top", view) << QString(view) << true << true;
        }
        QTest::newRow("years-new-year-two-columns") << QString("years") << true << false;
    }
    void catalogChangesKeepTheCardsInPlace() {
        QFETCH(QString, view);
        QFETCH(bool, newYear);
        QFETCH(bool, atTop);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QVERIFY(ui.init(QStringLiteral("keep-cards-") + QString::fromLatin1(QTest::currentDataTag()), "en", false,
                        seedMultiYearCatalog, catalogBatchSidecar(ui.dir.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        ui.backend->setGridGranularity(view);
        QTRY_VERIFY(named(ui.root, view + "List") && named(ui.root, view + "List")->isVisible());
        auto *list = named(ui.root, view + "List");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        settle(ui.window);
        auto *cards = ui.window->property("activeCompressedView").value<QObject *>();
        QVERIFY(cards);
        // Two years to a row: a new one moves every other card to the row below.
        if (QByteArray(QTest::currentDataTag()).endsWith("two-columns")) {
            if (!isOffscreenPlatform())
                QSKIP("Window sizes are owned by the compositor on a live session");
            ui.window->resize(QSize(1900, 740));
            QTRY_COMPARE(cards->property("yearColumns").toInt(), 2);
            settle(ui.window);
        }

        const QString cardName = view == "years" ? "yearCard_2022" : "monthCard_2022_4";
        auto cardY = [&] {
            auto *card = named(ui.root, cardName);
            return card && inViewport(card, list) ? card->mapToItem(list, QPointF(0, 0)).y() : -1e6;
        };
        if (!atTop) {
            QVERIFY(QMetaObject::invokeMethod(cards, "scrollToYearMonth", Q_ARG(QVariant, 2022), Q_ARG(QVariant, 4)));
            settle(ui.window);
            list->setProperty("contentY", list->property("contentY").toReal() - 57); // resting between rows
            settle(ui.window);
            QVERIFY(!list->property("atYBeginning").toBool() && !list->property("atYEnd").toBool());
        }
        const qreal before = cardY();
        QVERIFY(atTop || before > -1e6);
        const qreal contentY = list->property("contentY").toReal();
        const int activeYear = gridArea->property("activeYear").toInt();
        QSignalSpy activeYears(gridArea, SIGNAL(activeYearChanged()));

        QVERIFY(addNewestPhoto(ui.dir.filePath("data"), "newer", 16, 3000));
        if (newYear)
            QVERIFY(execCatalog(ui.dir.filePath("data"),
                                "UPDATE assets SET local_day = 20270115, capture_epoch_ms = 1800014400000 "
                                "WHERE asset_id = 'newer';"));
        QSignalSpy summaries(ui.backend.get(), &chitra::Backend::summariesChanged);
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->totalCount(), 108 * 6 + 1);
        QVERIFY(!summaries.isEmpty());
        if (atTop && !newYear) {
            settle(ui.window);
            QCOMPARE(list->property("contentY").toReal(), contentY);
        } else if (atTop) { // the new newest card comes into view
            settle(ui.window);
            auto *card = named(ui.root, view == "years" ? "yearCard_2027" : "monthCard_2027_1");
            QVERIFY(card && inViewport(card, list));
            QVERIFY(list->property("atYBeginning").toBool());
        } else {
            QCOMPARE(cardY(), before); // at once: no frame is drawn from the top
            settle(ui.window);
            QCOMPARE(cardY(), before);
            QCOMPARE(gridArea->property("activeYear").toInt(), activeYear);
            QCOMPARE(activeYears.count(), 0); // the timeline rail doesn't flash the newest year
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Keeping the place is for changes to the photos shown: another view opens at its newest.
    void switchingViewsOpensTheNewestCards_data() {
        QTest::addColumn<QString>("view");
        QTest::newRow("years") << QString("years");
        QTest::newRow("months") << QString("months");
    }
    void switchingViewsOpensTheNewestCards() {
        QFETCH(QString, view);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QVERIFY(ui.init("switch-view-cards-" + view, "en", false, seedMultiYearCatalog));
        ui.backend->setGridGranularity(view);
        QTRY_VERIFY(named(ui.root, view + "List") && named(ui.root, view + "List")->isVisible());
        settle(ui.window);
        auto *cards = ui.window->property("activeCompressedView").value<QObject *>();
        QVERIFY(cards);
        QVERIFY(QMetaObject::invokeMethod(cards, "scrollToYearMonth", Q_ARG(QVariant, 2022), Q_ARG(QVariant, 4)));
        settle(ui.window);
        QVERIFY(!named(ui.root, view + "List")->property("atYBeginning").toBool());

        ui.backend->setView("favorites"); // one photo of every month
        QTRY_COMPARE(ui.backend->totalCount(), 108);
        settle(ui.window);
        auto *list = named(ui.root, view + "List");
        QVERIFY(list && list->property("atYBeginning").toBool());
        auto *card = named(ui.root, view == "years" ? "yearCard_2026" : "monthCard_2026_12");
        QVERIFY(card && inViewport(card, list));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void resizeKeepsAnchorFocusAndSelection() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("resize-anchor", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(grid && gridArea);
        chitra::PhotoRowModel *model = ui.backend->rowModel();
        QSignalSpy resets(model, &QAbstractItemModel::modelReset);

        auto resizeTo = [&](const QSize &size) {
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->resize(size);
            ui.window->update();
            QVERIFY(rendered.wait(2000));
            QTRY_COMPARE(ui.window->size(), size);
        };

        // At the top: stays at the top whatever the column count.
        resizeTo(QSize(1400, 900));
        QTRY_VERIFY(grid->property("atYBeginning").toBool());
        resizeTo(QSize(760, 540));
        QTRY_VERIFY(grid->property("atYBeginning").toBool());
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);

        // Deep in the library: jump to March 2019, select two photos, focus one of them.
        resizeTo(QSize(1400, 900));
        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_VERIFY(!grid->property("moving").toBool());
        click(ui.window, ui.visibleTile("icloud|2019-03-1"), Qt::ControlModifier);
        click(ui.window, ui.visibleTile("icloud|2019-03-2"), Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 2);
        QCOMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-2"));

        int previousColumns = gridArea->property("computedColumns").toInt();
        for (const QSize size : {QSize(760, 540), QSize(1700, 1000), QSize(1000, 700), QSize(1400, 900)}) {
            resizeTo(size);
            const int columns = gridArea->property("computedColumns").toInt();
            QVERIFY2(columns != previousColumns, "each size must change the column count");
            QCOMPARE(model->columns(), columns);
            previousColumns = columns;
            ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 anchor after resize");
            QVERIFY(ui.visibleTile("icloud|2019-03-2") != nullptr); // the focused photo
            QCOMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-2"));
            QCOMPARE(ui.backend->selectedCount(), 2);
            QVERIFY(ui.backend->isSelected(model->indexForKey("icloud|2019-03-1")));
            QVERIFY(ui.backend->isSelected(model->indexForKey("icloud|2019-03-2")));
            QVERIFY(ui.snapshot(QString("%1x%2").arg(size.width()).arg(size.height())));
        }
        QCOMPARE(resets.count(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #307: the photo at the top of the view stays there through a column change even when
    // a probe of the view rests in the gap between two rows. In the gap, the top probe used to
    // find no row and restore nothing; the bottom one, to take a focused photo far below the
    // view for a visible one and scroll to it.
    void resizeKeepsTheTopPhotoFromARowGap() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("resize-anchor-gap", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(grid && gridArea);
        auto *content = qvariant_cast<QQuickItem *>(grid->property("contentItem"));
        QVERIFY(content);
        chitra::PhotoRowModel *model = ui.backend->rowModel();

        auto resizeTo = [&](const QSize &size) {
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->resize(size);
            ui.window->update();
            QVERIFY(rendered.wait(2000));
            QTRY_COMPARE(ui.window->size(), size);
        };

        resizeTo(QSize(1400, 900));
        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_VERIFY(!grid->property("moving").toBool());

        auto *settleTimer = gridArea->findChild<QObject *>("widthSettleTimer");
        QVERIFY(settleTimer);
        const qreal spacing = grid->property("spacing").toReal();
        QVERIFY(spacing > 2);
        // Scrolls a little so that the point `offset` px down the view is 2 px below a row.
        auto restProbeInGap = [&](qreal offset) {
            // A resize soon after another keeps the place of the first, however slow the machine is.
            QTRY_VERIFY(!settleTimer->property("running").toBool());
            settle(ui.window);
            const qreal probe = grid->property("contentY").toReal() + offset;
            QQuickItem *above = nullptr;
            for (QQuickItem *child : content->childItems()) {
                if (child->isVisible() && child->y() <= probe && child->y() + child->height() + spacing > probe)
                    above = child;
            }
            QVERIFY(above);
            const qreal gapY = above->y() + above->height() + 2;
            grid->setProperty("contentY", gapY - offset);
            settle(ui.window);
            int probed = 0;
            QVERIFY(QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, probed),
                                              Q_ARG(qreal, 16.0), Q_ARG(qreal, gapY)));
            QCOMPARE(probed, -1);
        };
        int previousColumns = gridArea->property("computedColumns").toInt();
        auto resizeKeepingTheTopPhoto = [&](const QSize &size) {
            // The first photo of the topmost tile row, which may be partly scrolled off.
            QQuickItem *top = nullptr;
            QPointF topPos;
            findItem(content, [&](QQuickItem *i) {
                if (!i->property("compositeKey").toString().startsWith("icloud|") || !i->isVisible())
                    return false;
                const QPointF pos = i->mapToItem(grid, QPointF(0, 0));
                const bool before = !top || pos.y() < topPos.y() || (pos.y() == topPos.y() && pos.x() < topPos.x());
                if (pos.y() + i->height() > 8 && pos.y() < grid->height() && before) {
                    top = i;
                    topPos = pos;
                }
                return false;
            });
            QVERIFY(top);
            const QString key = top->property("compositeKey").toString();

            resizeTo(size);
            const int columns = gridArea->property("computedColumns").toInt();
            QVERIFY2(columns != previousColumns, "each size must change the column count");
            QCOMPARE(model->columns(), columns);
            previousColumns = columns;
            settle(ui.window);
            QQuickItem *tile = ui.visibleTile(key);
            QVERIFY2(tile, qPrintable(key + " was at the top and left the view"));
            // At the top still: below a month header at most, not somewhere down the view. Above it in part, as
            // the photo in the middle of the view is the one that keeps its place (#966).
            const qreal y = tile->mapToItem(grid, QPointF(0, 0)).y();
            const qreal limit = tile->height() + 2 * spacing + 8;
            QVERIFY2(y > -tile->height() / 2 && y < limit,
                     qPrintable(QString("%1 is %2 px from the top, limit %3").arg(key).arg(y).arg(limit)));
        };

        for (const QSize size : {QSize(760, 540), QSize(1700, 1000)}) {
            restProbeInGap(8); // the top probe
            if (QTest::currentTestFailed())
                return;
            resizeKeepingTheTopPhoto(size);
            if (QTest::currentTestFailed())
                return;
        }

        // Focus a photo, leave it several screens below, and rest the bottom probe in a gap.
        resizeTo(QSize(1400, 900));
        previousColumns = gridArea->property("computedColumns").toInt();
        march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-1") != nullptr);
        QTRY_VERIFY(!grid->property("moving").toBool());
        click(ui.window, ui.visibleTile("icloud|2019-03-1"), Qt::ControlModifier);
        QCOMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-1"));
        grid->setProperty("contentY", grid->property("contentY").toReal() - 5 * grid->height());
        restProbeInGap(grid->height() - 8);
        if (QTest::currentTestFailed())
            return;
        QVERIFY(!ui.visibleTile("icloud|2019-03-1"));
        resizeKeepingTheTopPhoto(QSize(760, 900));
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 8. F0.8c thumbnail cap: a thumbnail the cap removed is fetched again through the
    //    sidecar's unchanged fetch_assets when its tile shows, and Diagnostics reports
    //    the cap and what it kept (screenshots for the dark/light/da/RTL matrix).
    void thumbnailCapRefetchesEvictedThumbnails_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        if (qEnvironmentVariable("CHITRA_QA_MATRIX") == "full") {
            QTest::newRow("light-en") << QString("en") << true;
            QTest::newRow("dark-da") << QString("da") << false;
            QTest::newRow("light-ar-rtl") << QString("ar") << true;
        }
    }

    void thumbnailCapRefetchesEvictedThumbnails() {
        QFETCH(QString, language);
        QFETCH(bool, light);

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString cmdLogPath = ui.dir.filePath("commands.jsonl");
        QVERIFY(saveSolidPng(ui.dir.filePath("red.png"), QColor("#d02040")));
        // The mock serves each thumbnail fetch with a red image written into the cache,
        // as chitra-sync does: file first, then asset_ready with its rel_path.
        const QString mockPath = fakeSidecar(ui.dir.path(), kDeliverThumb + R"PY(
def fetch(msg):
    if msg['tier'] == 'thumb':
        for aid in msg['asset_ids']:
            deliver(aid, here / 'red.png')
serve(log='commands.jsonl', auth_resume=lambda msg: auth(apple_id='qa@example.com'), fetch_assets=fetch)
)PY");
        QVERIFY(!mockPath.isEmpty());

        QVERIFY(ui.init("thumbnail-cap-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedCappedICloud, mockPath, true));
        QCOMPARE(ui.backend->totalCount(), 8);

        ui.verifyTileRenderedColor("icloud|new-0", isGreenPixel, "kept 2026 thumbnail, from disk");
        for (int i = 0; i < 4; ++i)
            ui.verifyTileRenderedColor(QString("icloud|old-%1").arg(i), isRedPixel, "evicted 2015 thumbnail, refetched");

        QFile logFile(cmdLogPath);
        QVERIFY(logFile.open(QIODevice::ReadOnly));
        QStringList fetched;
        for (const QByteArray &line : logFile.readAll().split('\n')) {
            const QJsonObject msg = QJsonDocument::fromJson(line).object();
            if (msg.value("cmd").toString() == "fetch_assets" && msg.value("tier").toString() == "thumb")
                for (const QJsonValue &id : msg.value("asset_ids").toArray())
                    fetched << id.toString();
        }
        fetched.sort();
        fetched.removeDuplicates();
        QCOMPARE(fetched, (QStringList{"old-0", "old-1", "old-2", "old-3"}));

        // Diagnostics: disk use and the cap. The newest year was kept whatever the cap.
        QTRY_COMPARE(ui.backend->thumbnailsKeptSince(), QDate(2026, 11, 15));
        pressChar(ui.window, 'D');
        auto *diagnostics = ui.window->findChild<QObject *>("debugDialog");
        QVERIFY(diagnostics);
        QTRY_VERIFY(diagnostics->property("opened").toBool());
        // Refetched old-* thumbnails wait for m_budgetTimer (3s) + ThumbnailCap::enforce to evict them back.
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->thumbnailFiles(), 8, 15000);
        auto *label = named(ui.root, "thumbnailDiskLabel");
        QVERIFY(label);
        // The UI formats dates in the active locale, including Arabic digits.
        // Asset identity, thumbnail pixels and the kept date are asserted above.
        const QString keptMonth = QLocale().toString(QDate(2026, 11, 15), QStringLiteral("MMMM yyyy"));
        QTRY_VERIFY2(label->property("text").toString().contains(keptMonth),
                     qPrintable(label->property("text").toString()));
        QVERIFY(label->isVisible() && label->height() > 0);
        QVERIFY(ui.snapshot("diagnostics"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!diagnostics->property("visible").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void delayedGridThumbnailKeepsPlaceholderThenShowsCorrectPixels() {
        UiHarness ui;
        const QString red = ui.dir.filePath("red.png");
        const QString release = ui.dir.filePath("release");
        QVERIFY(saveSolidPng(red, QColor("#d02040")));
        const QString mock = heldThumbSidecar(ui.dir.path(), "red.png");
        QVERIFY(!mock.isEmpty());
        const auto seedWithoutPixels = [](const QString &data, const QString &root) {
            if (!seedCappedICloud(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            for (const QString &path : db.clearTiers({chitra::CacheTier::Preview}))
                QFile::remove(QDir(root).filePath("cache/" + path));
            return true; // model a first visit before any preview has been acquired
        };
        QVERIFY(ui.init("delayed-grid", "en", false, seedWithoutPixels, mock, true));
        ui.verifyTileRenderedColor("icloud|new-0", isGreenPixel, "warm thumbnail stays immediate");
        auto *warm = ui.visibleTile("icloud|new-0");
        QVERIFY(warm);
        auto *warmImage = named(warm, "tileThumbnail");
        QVERIFY(warmImage);
        // Shown while no thumbnail can be downloaded. (Whether it took so long that a placeholder came first depends on the computer.)
        QTRY_COMPARE(warmImage->opacity(), 1.0);
        auto *tile = ui.visibleTile("icloud|old-0");
        QVERIFY(tile);
        auto *image = named(tile, "tileThumbnail");
        QVERIFY(image);
        QTRY_VERIFY(image->property("delayedLoad").toBool());
        QCOMPARE(image->opacity(), 0.0);
        QVERIFY(named(tile, "tilePhotoPlaceholder"));
        const QSizeF size = tile->size();
        QVERIFY(ui.snapshot("waiting"));
        QVERIFY(writeFile(release, "ready"));
        ui.verifyTileRenderedColor("icloud|old-0", isRedPixel, "delayed thumbnail has correct asset pixels");
        QTRY_COMPARE(image->opacity(), 1.0);
        QCOMPARE(tile->size(), size);
        QVERIFY(image->property("delayedLoad").toBool());
        QVERIFY(ui.snapshot("ready"));
    }

    // A cover crops around its point, always covers its box, and only moves what it has decoded.
    void coverImageCropsAroundItsFocus() {
        QQmlEngine engine;
        auto *provider = new BandedProvider; // the engine's
        engine.addImageProvider("banded", provider);
        QQuickWindow window;
        window.resize(240, 120);
        window.setColor(Qt::white);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport \"qrc:/\"\nItem { width: 240; height: 120\n"
                          "CoverImage { objectName: 'cover'; x: 10; y: 10; width: 100; height: 100; asynchronous: true\n"
                          "  retainWhileLoading: true; sourceSize: Qt.size(100, 100) }\n"
                          "Image { objectName: 'plain'; x: 130; y: 10; width: 100; height: 100; asynchronous: true\n"
                          "  fillMode: Image.PreserveAspectCrop; sourceSize: Qt.size(100, 100) } }", QUrl());
        std::unique_ptr<QObject> object(component.create());
        QVERIFY2(object, qPrintable(component.errorString()));
        auto *scene = qobject_cast<QQuickItem *>(object.get());
        scene->setParentItem(window.contentItem());
        auto *cover = named(scene, "cover");
        auto *plain = named(scene, "plain");

        const auto at = [&](int x, int y) {
            window.update();
            const QImage frame = grabScene(&window);
            return frame.pixelColor((QPointF(cover->x() + x, cover->y() + y) * frame.devicePixelRatio()).toPoint()).name();
        };
        const QString red("#d02040"), green("#208050"), blue("#2040d0");
        for (const bool tall : {false, true}) {
            const QString source = tall ? "image://banded/tall" : "image://banded/wide";
            cover->setProperty("source", source);
            plain->setProperty("source", source);
            cover->setProperty("focusX", QVariant());
            cover->setProperty("focusY", QVariant());
            QTRY_COMPARE(cover->property("status").toInt(), 1);
            QTRY_COMPARE(plain->property("status").toInt(), 1);
            // The two ends of the longer side, just inside the box.
            const auto start = [&] { return tall ? at(50, 1) : at(1, 50); };
            const auto end = [&] { return tall ? at(50, 98) : at(98, 50); };
            // With no point it's the middle, pixel for pixel as PreserveAspectCrop.
            QTRY_COMPARE(start(), red);
            QCOMPARE(end(), red);
            const QImage frame = grabScene(&window);
            QCOMPARE(cropScene(frame, QRect(10, 10, 100, 100)), cropScene(frame, QRect(130, 10, 100, 100)));
            const int requests = provider->requests;
            const char *axis = tall ? "focusY" : "focusX";
            cover->setProperty(axis, 0.95);
            QTRY_COMPARE(end(), blue);
            cover->setProperty(axis, 1.0);
            QTRY_COMPARE(end(), blue); // no further than the picture's edge
            cover->setProperty(axis, 0.0);
            QTRY_COMPARE(start(), green);
            QVERIFY(end() != QString("#ffffff"));
            cover->setX(12);
            QCOMPARE(start(), green);
            cover->setX(10);
            QCOMPARE(provider->requests.load(), requests);
        }

        // A new picture with a new point: the old one stays where it was until the new one is there.
        cover->setProperty("source", "image://banded/wide");
        cover->setProperty("focusX", 0.0);
        cover->setProperty("focusY", QVariant());
        QTRY_COMPARE(cover->property("status").toInt(), 1);
        QTRY_COMPARE(at(1, 50), green);
        cover->setProperty("focusX", 1.0);
        cover->setProperty("source", "image://banded/held-wide");
        QCoreApplication::processEvents();
        QCOMPARE(cover->property("status").toInt(), 2); // Image.Loading
        if (QLibraryInfo::version() >= QVersionNumber(6, 8)) // older Qt keeps no picture while the next loads
            QCOMPARE(at(1, 50), green);
        provider->gate.release();
        QTRY_COMPARE(at(98, 50), blue);
    }

    // The heroes of the year and month cards crop around their photo's point.
    void compressedHeroesCropAroundTheirFocus() {
        UiHarness ui;
        QVERIFY(ui.init("hero-focus", "en", false, seedCappedICloud));
        const QString url = bandedPicture(ui.dir.filePath("wide.png"), QSize(1600, 100));
        QVERIFY(!url.isEmpty());
        for (const QString view : {"years", "months"}) {
            click(ui.window, named(ui.root, "granularity_" + view));
            QTRY_COMPARE(ui.backend->gridGranularity(), view);
            auto *list = named(ui.root, view + "List");
            QVERIFY(list);
            QObject *views = list->parentItem();
            const char *property = view == "years" ? "yearSummaries" : "monthSummaries";
            for (const bool focused : {false, true}) {
                QVariantMap hero{{"thumbUrl", url}, {"compositeKey", QString()}};
                if (focused)
                    hero.insert("focusX", 0.97);
                // Two heroes, so that the second slot's wiring is checked too.
                QVariantMap summary = ui.backend->property(property).toList().value(0).toMap();
                summary.insert("heroes", QVariantList{hero, hero});
                QVERIFY(views->setProperty(property, QVariantList{summary}));
                const QString card = view == "years"
                    ? QStringLiteral("yearCard_%1").arg(summary.value("year").toInt())
                    : QStringLiteral("monthCard_%1_%2").arg(summary.value("year").toInt()).arg(summary.value("month").toInt());
                for (int slot = 0; slot < 2; ++slot) {
                    const auto rightEdge = [&]() -> QString {
                        QList<QQuickItem *> heroes;
                        std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                            if (item->property("compositeKey").isValid() && item->width() > 0)
                                heroes << item;
                            for (QQuickItem *child : item->childItems())
                                walk(child);
                        };
                        if (auto *found = named(ui.root, card))
                            walk(found);
                        if (heroes.size() != 2)
                            return {};
                        ui.window->update();
                        const QImage frame = grabScene(ui.window);
                        const QPointF point = heroes[slot]->mapToScene(QPointF(heroes[slot]->width() - 4, heroes[slot]->height() / 4));
                        return frame.pixelColor((point * frame.devicePixelRatio()).toPoint()).name();
                    };
                    QTRY_COMPARE(rightEdge(), QString(focused ? "#2040d0" : "#d02040"));
                }
            }
        }
        // The catalog is offline, which warns; the bindings must not.
        QCOMPARE(ui.warnings.filter(QStringLiteral("Unable to assign")), QStringList());
        QCOMPARE(ui.warnings.filter(QStringLiteral("Error:")), QStringList());
    }

    void cachedThumbnailsDoNotInstantiatePreviews() {
        UiHarness ui;
        QVERIFY(ui.init("cached-without-preview-work", "en", false, seedCappedICloud));
        ui.verifyTileRenderedColor("icloud|new-0", isGreenPixel, "sharp cached asset");
        auto *tile = ui.visibleTile("icloud|new-0");
        QVERIFY(tile);
        QVERIFY2(!named(tile, "tilePreview"), "cached tiles must not instantiate a second image");
        click(ui.window, named(ui.root, "granularity_years"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        auto *card = named(ui.root, "yearCard_2026");
        QTRY_VERIFY(card != nullptr);
        auto *hero = findItem(card, [](QQuickItem *item) {
            return item->property("compositeKey").toString().startsWith("icloud|new-");
        });
        QVERIFY(hero);
        QTRY_VERIFY(findItem(hero, [](QQuickItem *item) {
            return item->property("paintedWidth").isValid() && item->property("status").toInt() == 1;
        }));
        QVERIFY2(!named(hero, "heroPreview"), "cached heroes must not instantiate a second image");
    }

    void mixedMediaKeepsCachedPixelsDuringReflow() {
        UiHarness ui;
        const auto seed = [](const QString &data, const QString &root) {
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "Synthetic", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            QVector<chitra::LightAsset> assets;
            for (int i = 0; i < 72; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString(i % 2 == 0 ? "video-%1" : "photo-%1").arg(i);
                a.filename = a.assetId + (i % 2 == 0 ? ".MP4" : ".HEIC");
                a.flags = i % 2 == 0 ? chitra::FlagVideo : 0;
                a.thumbChecksum = "t-" + a.assetId;
                const QDate day = QDate(2026, 11, 15).addDays(-i / 6);
                a.localDay = day.year() * 10000 + day.month() * 100 + day.day();
                a.captureEpochMs = QDateTime(day, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
                a.width = 96; a.height = 72;
                QImage image(96, 72, QImage::Format_RGB32);
                image.fill(i % 2 == 0 ? QColor("#208050") : QColor("#d02040"));
                QByteArray png; QBuffer buffer(&png);
                if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")
                    || cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png).isEmpty())
                    return false;
                assets.push_back(a);
            }
            return fixtures::seedAssets(db, "icloud", assets);
        };
        QVERIFY(ui.init("video-cue-reflow", "en", false, seed));
        ui.verifyTileRenderedColor("icloud|video-0", isGreenPixel, "known cached video poster");
        for (const int width : {760, 1120, 800, 1000, 760, 1120}) {
            ui.window->resize(width, 740);
            ui.verifyTileRenderedColor("icloud|video-0", isGreenPixel, "same video after window reflow");
        }

    }

    // Dragging the window's edge stretches the photos in the columns they have, asks for no new
    // thumbnails on the way and keeps the photo in view where it is. Once the width rests, the
    // grid takes the columns that fit, once. At the top of the library, it stays there.
    void widthDragStretchesThenFitsColumnsOnce_data() {
        QTest::addColumn<bool>("scrolled");
        QTest::addColumn<bool>("animations");
        QTest::newRow("scrolled") << true << true;
        QTest::newRow("top") << false << true;
        QTest::newRow("no-animations") << true << false;
    }

    void widthDragStretchesThenFitsColumnsOnce() {
        QFETCH(bool, scrolled);
        QFETCH(bool, animations);
        if (!isOffscreenPlatform())
            QSKIP("a compositor decides the width of each step");
        UiHarness ui;
        ui.desktopAnimations = animations;
        QVERIFY(ui.init("width-drag", "en", false, seedMultiYearCatalog));
        auto *area = named(ui.root, "gridArea");
        auto *list = named(ui.root, "gridList");
        QVERIFY(area && list);
        ui.window->resize(1500, 740);
        ui.backend->setGridGranularity("all"); // one block of photos, so each row is full
        QTRY_VERIFY(ui.backend->rowModel()->denseMode());
        QTRY_VERIFY(area->property("heldColumns").toInt() > 0 && !area->property("zoomBusy").toBool());
        const int startCols = area->property("computedColumns").toInt();
        QCOMPARE(area->property("heldColumns").toInt(), startCols);
        if (scrolled) {
            const int middle = ui.backend->rowModel()->rowCount() / 2;
            QMetaObject::invokeMethod(list, "positionViewAtIndex", Q_ARG(int, middle), Q_ARG(int, 0));
            settle(ui.window);
        }

        const auto tiles = [&] {
            QList<QPointer<QQuickItem>> all, shown;
            collectNamed(list, "tileThumbnail", all);
            for (const auto &tile : std::as_const(all))
                if (tile && inViewport(tile, list) && !tile->property("contentKey").toString().isEmpty())
                    shown << tile;
            return shown;
        };
        QTRY_VERIFY([&] {
            const auto shown = tiles();
            return !shown.isEmpty() && std::all_of(shown.cbegin(), shown.cend(), [](const auto &t) { return t->property("status").toInt() == 1; });
        }());
        // The photo nearest the height that stays put.
        const auto centerY = [&](QQuickItem *tile) { return tile->mapToItem(list, QPointF(0, tile->height() / 2)).y(); };
        QString watched;
        double watchedY = 0, nearest = 1e9;
        for (const auto &tile : tiles()) {
            const double off = std::abs(centerY(tile) - list->height() * 0.4);
            if (off < nearest && tile->mapToItem(list, QPointF()).x() < 4) {
                nearest = off;
                watched = tile->property("contentKey").toString();
                watchedY = centerY(tile);
            }
        }
        const auto watchedNow = [&]() -> double {
            for (const auto &tile : tiles())
                if (tile->property("contentKey").toString() == watched)
                    return centerY(tile);
            return -1e6;
        };

        int columnChanges = 0;
        QObject guard;
        const auto count = [&columnChanges] { ++columnChanges; };
        connect(ui.backend->rowModel(), &chitra::PhotoRowModel::columnsChanged, &guard, count);
        std::vector<std::unique_ptr<QSignalSpy>> sources;
        for (const auto &tile : tiles())
            sources.push_back(std::make_unique<QSignalSpy>(tile.data(), SIGNAL(sourceChanged(QUrl))));

        auto *rest = area->findChild<QObject *>("widthSettleTimer");
        QVERIFY(rest);
        rest->setProperty("interval", 60000); // however slow this computer is, the width doesn't rest on the way
        for (int width = 1485; width >= 1200; width -= 15) {
            ui.window->resize(width, 740);
            QTest::qWait(8);
            QCOMPARE(area->property("computedColumns").toInt(), startCols);
            const double used = startCols * (area->property("tileSize").toDouble() + area->property("tileGap").toDouble());
            QVERIFY(std::abs(used - area->property("usableWidth").toDouble()) <= startCols + 6);
            if (scrolled)
                QVERIFY2(std::abs(watchedNow() - watchedY) < 24, qPrintable(QStringLiteral("%1 -> %2 at %3").arg(watchedY).arg(watchedNow()).arg(width)));
            else
                QVERIFY(list->property("atYBeginning").toBool());
        }
        QCOMPARE(columnChanges, 0);
        for (const auto &spy : sources)
            QCOMPARE(spy->count(), 0);

        QSignalSpy scale(area, SIGNAL(visualScaleChanged()));
        rest->setProperty("interval", 160);
        QTRY_COMPARE(columnChanges, 1);
        QTRY_VERIFY(!area->property("zoomBusy").toBool() && area->property("coverState").toInt() == 0);
        QCOMPARE(scale.count() > 0, animations);
        QCOMPARE(area->property("visualScale").toDouble(), 1.0);
        QVariant fitting;
        QVERIFY(QMetaObject::invokeMethod(area, "fittingColumns", Q_RETURN_ARG(QVariant, fitting)));
        QCOMPARE(area->property("computedColumns").toInt(), fitting.toInt());
        QVERIFY(fitting.toInt() < startCols);
        QTRY_COMPARE(area->property("settledDecodePixels").toInt(), area->property("targetDecodePixels").toInt());
        QCOMPARE(columnChanges, 1);
        if (scrolled)
            QVERIFY2(std::abs(watchedNow() - watchedY) < area->property("tileSize").toDouble() * 1.5, qPrintable(QStringLiteral("%1 -> %2").arg(watchedY).arg(watchedNow())));
        else
            QVERIFY(list->property("atYBeginning").toBool());
        ui.verifyTileRenderedColor(scrolled ? watched : tiles().constFirst()->property("contentKey").toString(), isGreenPixel, "photo after the drag");

        // Photos of less than two thirds of their size don't wait for the width to rest.
        QTRY_VERIFY(area->property("heldColumns").toInt() > 0);
        rest->setProperty("interval", 60000);
        ui.window->resize(760, 740);
        QTRY_COMPARE(columnChanges, 2);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // With a GPU, a picture of the old layout covers a column change: no frame of a zoom step or of
    // the fit after a width change shows a tile without its photo. In Days, where a heading's row can
    // come to hold tiles that have no picture to keep, and where gaps in the old layout must not show
    // the new one loading. The photos keep their brightness through the fade.
    void columnChangesNeverShowEmptyTiles() {
        UiHarness ui;
        QVERIFY(ui.init("column-cover", "en", false, seedMultiYearCatalog));
        auto *area = named(ui.root, "gridArea");
        auto *list = named(ui.root, "gridList");
        QVERIFY(area && list);
        ui.window->resize(1300, 740);
        QTRY_VERIFY(area->property("heldColumns").toInt() > 0 && !area->property("zoomBusy").toBool());
        if (!area->property("canCover").toBool())
            QSKIP("the software renderer has no cover");
        QMetaObject::invokeMethod(list, "positionViewAtIndex", Q_ARG(int, ui.backend->rowModel()->rowCount() / 2), Q_ARG(int, 0));
        settle(ui.window);
        const QColor empty(ui.theme->property("colors").toMap().value("lighter_background").toString());
        QVERIFY(empty.isValid());
        double brightest = 0; // of the photos' green in the frame emptyShare() looked at
        const auto emptyShare = [&] {
            const QImage frame = grabScene(ui.window);
            const QRectF grid = ui.root->mapRectFromItem(list->parentItem(), QRectF(list->x() + 4, list->y() + 4,
                list->width() - 8, list->height() - 8));
            int found = 0, all = 0;
            std::vector<int> greens;
            for (double y = grid.top(); y < grid.bottom(); y += 7) {
                for (double x = grid.left(); x < grid.right(); x += 7, ++all) {
                    const QColor c = frame.pixelColor((QPointF(x, y) * frame.devicePixelRatio()).toPoint());
                    found += std::abs(c.red() - empty.red()) < 4 && std::abs(c.green() - empty.green()) < 4
                        && std::abs(c.blue() - empty.blue()) < 4;
                    greens.push_back(c.green());
                }
            }
            std::nth_element(greens.begin(), greens.end() - int(greens.size()) / 5, greens.end());
            brightest = *(greens.end() - int(greens.size()) / 5);
            return double(found) / all;
        };
        QTRY_VERIFY(emptyShare() < 0.005); // a few pixels of the headings have that colour
        QCOMPARE(brightest, 128.0);
        const auto changesColumnsCovered = [&](const std::function<void()> &change) {
            const int before = area->property("computedColumns").toInt();
            change();
            QElapsedTimer clock;
            clock.start();
            double most = 0, dimmest = 255;
            int covered = 0;
            while (clock.elapsed() < 3000) {
                // Before the change, a jump in width can bring in a row of new photos, which load.
                const double share = emptyShare();
                if (area->property("coverState").toInt() != 0 || area->property("computedColumns").toInt() != before) {
                    covered += area->property("coverState").toInt() > 1;
                    most = std::max(most, share);
                    dimmest = std::min(dimmest, brightest);
                }
                QCoreApplication::processEvents();
                if (area->property("computedColumns").toInt() != before && area->property("coverState").toInt() == 0
                    && !area->property("zoomBusy").toBool())
                    break;
            }
            QVERIFY(area->property("computedColumns").toInt() != before);
            QVERIFY(covered > 1);
            QCOMPARE(area->property("coverState").toInt(), 0);
            QVERIFY(!named(ui.root, "gridCover")->isVisible());
            QVERIFY2(most < 0.02, qPrintable(QStringLiteral("%1 of a frame was empty tiles").arg(most)));
            QVERIFY2(dimmest > 120, qPrintable(QStringLiteral("the photos dimmed to %1").arg(dimmest)));
        };
        changesColumnsCovered([&] { pressChar(ui.window, '-'); });
        changesColumnsCovered([&] { pressChar(ui.window, '+'); });
        ui.window->resize(1310, 740);
        if (QTest::qWaitFor([&] { return ui.window->width() == 1310; }, 500)) // not in a tiled window
            changesColumnsCovered([&] { ui.window->resize(1800, 740); });
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A column change waits for the cover's picture. This says when it is there: every step made
    // meanwhile counts once, and a jump, an opened photo or a picture that never comes doesn't lose
    // one or leave the cover behind.
    void changesWaitingForTheCoverAreMadeOnce() {
        if (!isOffscreenPlatform())
            QSKIP("a GPU takes the picture itself: columnChangesNeverShowEmptyTiles");
        UiHarness ui;
        QVERIFY(ui.init("cover-steps", "en", false, seedMultiYearCatalog));
        auto *area = named(ui.root, "gridArea");
        auto *list = named(ui.root, "gridList");
        QVERIFY(area && list);
        ui.window->resize(1300, 740);
        QTRY_VERIFY(area->property("heldColumns").toInt() > 0 && !area->property("zoomBusy").toBool());
        area->setProperty("coverSupported", true);
        auto *model = ui.backend->rowModel();
        const auto stepped = [&](int cols, int dir) {
            return ui.backend->steppedGridColumns(cols, dir, area->property("minColumns").toInt(),
                                                  area->property("maxColumns").toInt(), area->property("autoColumns").toInt());
        };
        const auto state = [&] { return area->property("coverState").toInt(); };
        const auto rested = [&] { return state() == 0 && !named(ui.root, "gridCover")->property("item").value<QObject *>() && !area->property("zoomBusy").toBool(); };

        // Not a key press, which can let a frame through; and no picture but the one this test reports.
        const auto step = [&](int dir) {
            QMetaObject::invokeMethod(area, "stepZoom", Q_ARG(QVariant, dir), Q_ARG(QVariant, -1), Q_ARG(QVariant, -1), Q_ARG(QVariant, false));
            if (auto *picture = named(ui.root, "gridPicture"))
                picture->setProperty("sourceItem", QVariant::fromValue<QQuickItem *>(nullptr));
        };

        const int start = model->columns();
        const int one = stepped(start, -1), two = stepped(one, -1);
        step(-1);
        step(-1);
        QCOMPARE(state(), 1);
        QCOMPARE(model->columns(), start);
        QVERIFY(QMetaObject::invokeMethod(area, "coverCaptured"));
        QCOMPARE(model->columns(), two);
        QVERIFY(state() > 1);
        // A click on the picture isn't one on the photo that is now under it.
        const auto clickAPhoto = [&] {
            const AtSpeed whileTheCoverIsUp;
            const QPointF at = list->mapToScene(QPointF(30, list->height() * 0.5));
            QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at.toPoint());
        };
        ui.backend->setFocusedIndex(0);
        clickAPhoto();
        // Nor does a drag take that one along.
        ui.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) {});
        QObject *handler = nullptr;
        for (QQuickItem *above = list; above && !handler; above = above->parentItem())
            handler = above->findChild<QObject *>("gridTileDrag");
        QVERIFY(handler);
        QSignalSpy drags(handler, SIGNAL(activeChanged()));
        const auto dragAPhoto = [&] {
            const AtSpeed whileTheCoverIsUp;
            const QPoint from = list->mapToScene(QPointF(30, list->height() * 0.5)).toPoint();
            QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, from);
            QTest::mouseMove(ui.window, from + QPoint(80, 40));
            QTest::mouseMove(ui.window, from + QPoint(120, 60));
            QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, from + QPoint(120, 60));
        };
        dragAPhoto();
        QCOMPARE(drags.count(), 0);
        QVERIFY(state() > 1);
        QCOMPARE(ui.backend->focusedIndex(), 0);
        QTRY_VERIFY(rested());
        QCOMPARE(model->columns(), two);
        clickAPhoto();
        QTRY_VERIFY(ui.backend->focusedIndex() > 0);
        dragAPhoto();
        QVERIFY(drags.count() > 0);
        QTRY_VERIFY(!handler->property("active").toBool());

        // No picture comes.
        step(1);
        QCOMPARE(model->columns(), two);
        QTRY_COMPARE(model->columns(), one);
        QTRY_VERIFY(rested());

        // A jump finds its row in the new columns.
        step(-1);
        QCOMPARE(state(), 1);
        QVERIFY(QMetaObject::invokeMethod(area, "jumpGridToYearMonth", Q_ARG(QVariant, 2019), Q_ARG(QVariant, 3), Q_ARG(QVariant, QString())));
        QCOMPARE(model->columns(), two);
        settle(ui.window);
        int top = -1;
        QMetaObject::invokeMethod(list, "indexAt", Q_RETURN_ARG(int, top), Q_ARG(double, 16.0), Q_ARG(double, list->property("contentY").toDouble() + 8));
        QCOMPARE(model->localDayAt(model->assetIndexAt(top + 1, 0)), 20190315);
        QTRY_VERIFY(rested());

        // So does a key: End shows the last photo, and Home the first.
        const auto inView = [&](int asset) {
            const int row = model->rowForAssetIndex(asset);
            QQuickItem *item = nullptr;
            QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, item), Q_ARG(int, row));
            const double top = list->property("contentY").toDouble();
            return item && item->y() + item->height() > top && item->y() < top + list->height();
        };
        step(1);
        QCOMPARE(state(), 1);
        ui.backend->moveFocusEnd();
        QCOMPARE(model->columns(), one);
        settle(ui.window);
        QVERIFY(inView(model->totalAssets() - 1));
        QTRY_VERIFY(rested());
        QVERIFY(inView(model->totalAssets() - 1));
        step(-1);
        QCOMPARE(state(), 1);
        ui.backend->moveFocusHome();
        QCOMPARE(model->columns(), two);
        settle(ui.window);
        QVERIFY(inView(0));
        QTRY_VERIFY(rested());

        // Going back shows the photo that was at the top, not the focused one of its row: with a column
        // less, the last of a day's six photos moves to a row of its own.
        const auto stepNow = [&](int dir, int columns) {
            step(dir);
            QVERIFY(QMetaObject::invokeMethod(area, "coverCaptured"));
            QCOMPARE(model->columns(), columns);
            QTRY_VERIFY(rested());
        };
        QCOMPARE(one, 6);
        stepNow(1, one);
        int row = model->rowCount() / 2;
        while (row < model->rowCount() && model->assetIndexAt(row, 5) < 0)
            ++row;
        const int leading = model->assetIndexAt(row, 0);
        QVERIFY(leading >= 0);
        ui.backend->setFocusedIndex(leading + 5);
        step(1);
        QCOMPARE(state(), 1);
        QVariant now;
        QVERIFY(QMetaObject::invokeMethod(area, "settleColumns", Q_RETURN_ARG(QVariant, now), Q_ARG(QVariant, row), Q_ARG(QVariant, false)));
        QCOMPARE(state(), 0);
        QCOMPARE(model->columns(), start);
        QCOMPARE(now.toInt(), model->rowForAssetIndex(leading));
        QVERIFY(now.toInt() != model->rowForAssetIndex(leading + 5));
        QTRY_VERIFY(rested());
        stepNow(-1, one);
        stepNow(-1, two);

        // A pinch starts from the step just made, without the picture.
        step(1);
        QCOMPARE(state(), 1);
        QVERIFY(QMetaObject::invokeMethod(area, "beginZoomGesture"));
        QCOMPARE(state(), 0);
        QCOMPARE(model->columns(), one);
        QTRY_VERIFY(rested());
        stepNow(-1, two);

        // A photo opened in the same moment.
        step(1);
        QCOMPARE(state(), 1);
        ui.backend->openViewer(0);
        QTRY_COMPARE(model->columns(), one);
        QTRY_VERIFY(rested());
        ui.backend->closeViewer();
        QTRY_VERIFY(area->property("canCover").toBool());

        // Steps still waiting when another view is picked aren't made there.
        step(-1);
        step(-1);
        QCOMPARE(state(), 1);
        ui.backend->setGridGranularity("months");
        QTRY_VERIFY(rested());
        QTest::qWait(50);
        QCOMPARE(ui.backend->gridGranularity(), QString("months"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A step to the count that fits by itself keeps the zoom as it is, which must not leave the columns
    // that a width change holds.
    void zoomStepWhileTheWidthChangesIsMade() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        QVERIFY(ui.init("step-in-hold", "en", false, seedMultiYearCatalog));
        auto *area = named(ui.root, "gridArea");
        QVERIFY(area);
        area->setProperty("coverSupported", false);
        ui.window->resize(1500, 740);
        QTRY_VERIFY(area->property("heldColumns").toInt() > 0 && !area->property("zoomBusy").toBool());
        area->findChild<QObject *>("widthSettleTimer")->setProperty("interval", 60000);
        const int held = area->property("computedColumns").toInt();
        const auto fitting = [&] {
            QVariant n;
            QMetaObject::invokeMethod(area, "fittingColumns", Q_RETURN_ARG(QVariant, n));
            return n.toInt();
        };
        for (int width = 1490; fitting() == held && width > 1100; width -= 10) {
            ui.window->resize(width, 740);
            QTest::qWait(10);
        }
        QCOMPARE(fitting(), held - 1);
        QCOMPARE(area->property("computedColumns").toInt(), held);
        QMetaObject::invokeMethod(area, "stepZoom", Q_ARG(QVariant, 1), Q_ARG(QVariant, -1), Q_ARG(QVariant, -1), Q_ARG(QVariant, false));
        QCOMPARE(area->property("computedColumns").toInt(), held - 1);
    }

    // A view without the timeline (photos of one month) is wider. Opening it, or leaving it, lays its
    // photos out in the right columns at once: they stretch only while the pane itself is resized.
    void openingAOneMonthAlbumLaysOutOnce() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        const auto seed = [](const QString &data, const QString &root) {
            return seedMultiYearCatalog(data, root)
                && execCatalog(data, "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'al', 'album', 'March');"
                                     "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT source_id, 'al', asset_id "
                                     "FROM assets WHERE local_day = 20190315;");
        };
        QVERIFY(ui.init("one-month-album", "en", false, seed));
        auto *area = named(ui.root, "gridArea");
        QVERIFY(area);
        const auto fits = [&](double usable) {
            return ui.backend->computeGridLayout(false, usable, ui.window->screen()->size().width(), ui.window->devicePixelRatio(), 1.0)
                .value("columns").toInt();
        };
        // A width where the timeline's makes the difference.
        QTRY_VERIFY(area->property("heldColumns").toInt() > 0 && area->property("scrubberWidth").toInt() > 0);
        const int timeline = area->property("scrubberWidth").toInt();
        const int around = ui.window->width() - area->property("usableWidth").toInt();
        int usable = 900;
        while (usable < 1200 && fits(usable) == fits(usable + timeline))
            ++usable;
        usable += timeline / 2; // clear of the edge
        ui.window->resize(usable + around, 740);
        QTRY_COMPARE(area->property("usableWidth").toInt(), usable);
        QTRY_VERIFY(!area->property("zoomBusy").toBool() && area->property("computedColumns").toInt() == fits(usable));
        const int library = area->property("computedColumns").toInt();
        const int album = fits(usable + timeline);
        QVERIFY(album > library);
        QSignalSpy columns(ui.backend->rowModel(), &chitra::PhotoRowModel::columnsChanged);
        QSignalSpy tiles(area, SIGNAL(tileSizeChanged()));
        ui.backend->openAlbum("icloud", "al");
        QTRY_COMPARE(area->property("scrubberWidth").toInt(), 0);
        QCOMPARE(area->property("computedColumns").toInt(), album);
        QTest::qWait(400);
        QCOMPARE(columns.count(), 1);
        QCOMPARE(tiles.count(), 1);
        ui.backend->setView("all");
        QTRY_VERIFY(area->property("scrubberWidth").toInt() > 0);
        QCOMPARE(area->property("computedColumns").toInt(), library);
        QTest::qWait(400);
        QCOMPARE(columns.count(), 2);
        QCOMPARE(tiles.count(), 2);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void gridPreviewRemainsVisibleDuringDelayedThumbnail_data() {
        QTest::addColumn<bool>("light");
        QTest::newRow("dark") << false;
        QTest::newRow("light") << true;
    }

    void gridPreviewRemainsVisibleDuringDelayedThumbnail() {
        QFETCH(bool, light);
        UiHarness ui;
        const QString blue = ui.dir.filePath("blue.png"), red = ui.dir.filePath("red.png");
        const QString release = ui.dir.filePath("release");
        QVERIFY(saveSolidPng(blue, QColor("#2050d0")));
        QVERIFY(saveSolidPng(red, QColor("#d02040")));
        const QString mock = heldThumbSidecar(ui.dir.path(), "red.png");
        QVERIFY(!mock.isEmpty());
        const auto seed = [&blue](const QString &data, const QString &root) {
            if (!seedCappedICloud(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            return !cache.ensurePreview("t-old-0", blue).isEmpty();
        };
        QVERIFY(ui.init("preview-" + QString(light ? "light" : "dark"), "en", light, seed, mock, true));
        auto *tile = ui.visibleTile("icloud|old-0");
        QVERIFY(tile);
        ui.verifyTileRenderedColor("icloud|old-0", isBluePixel, "recognizable preview while larger thumbnail is held");
        auto *sharp = named(tile, "tileThumbnail");
        QVERIFY(sharp);
        QVERIFY(sharp->property("delayedLoad").toBool());
        QTRY_COMPARE(sharp->property("status").toInt(), 2);
        const QUrl pendingSource = sharp->property("source").toUrl();
        // Preview readiness uses the same keyed notification as cache arrival.
        // It must not cancel/restart the sharp request already in flight.
        ui.backend->assetThumbReady("icloud|old-0");
        QCOMPARE(sharp->property("source").toUrl(), pendingSource);
        QVERIFY(!named(tile, "tilePhotoPlaceholder"));
        QVERIFY(ui.snapshot("waiting"));
        QVERIFY(writeFile(release, "ready"));
        QTRY_COMPARE(named(tile, "tileThumbnail")->property("status").toInt(), 1);
        QTRY_COMPARE(named(tile, "tileThumbnail")->opacity(), 1.0);
        ui.verifyTileRenderedColor("icloud|old-0", isRedPixel, "sharp thumbnail replaces the same asset preview");
        QVERIFY(ui.snapshot("ready"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void tileFocusAndSelectionRingsArePainted_data() {
        QTest::addColumn<bool>("light");
        QTest::newRow("dark") << false;
        QTest::newRow("light") << true;
    }

    // The accent ring at a tile's edge, 2 px for the focus and 3 px for the selection, with a
    // dark hairline inside it, and none of it on any other tile.
    void tileFocusAndSelectionRingsArePainted() {
        QFETCH(bool, light);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("tile-rings-") + (light ? "light" : "dark"), "en", light, seedMultiYearCatalog));
        const QString first = QStringLiteral("icloud|2026-12-0"), second = QStringLiteral("icloud|2026-12-1");
        const QColor photo("#208050");
        ui.verifyTileRenderedColor(first, [&](const QColor &c) { return sameColor(c, photo); }, "the first photo");
        ui.verifyTileRenderedColor(second, [&](const QColor &c) { return sameColor(c, photo); }, "the second photo");
        // The colors from the tile's left edge inwards, halfway down.
        const auto edge = [&](const QString &key) {
            QStringList colors;
            const QImage frame = grabScene(ui.window);
            auto *tile = ui.visibleTile(key);
            for (int x = 0; tile && x < 6; ++x) {
                const QPointF at = tile->mapToScene(QPointF(x + 0.5, tile->height() / 2)) * frame.devicePixelRatio();
                const QColor c = frame.pixelColor(int(at.x()), int(at.y()));
                colors << (sameColor(c, ui.theme->accent()) ? "accent" : sameColor(c, photo) ? "photo"
                           : c.lightness() < photo.lightness() / 2 ? "dark" : c.name());
            }
            return colors.join(' ');
        };
        const QString plain = "photo photo photo photo photo photo";
        const QString focused = "accent accent dark photo photo photo";
        const QString selected = "accent accent accent dark photo photo";
        ui.backend->setFocusedIndex(0);
        QTRY_COMPARE(edge(first), focused);
        QCOMPARE(edge(second), plain);
        ui.backend->toggleSelected(1);
        QTRY_COMPARE(edge(second), selected);
        QCOMPARE(edge(first), focused);
        ui.backend->toggleSelected(0); // focused and selected: drawn as selected
        QTRY_COMPARE(edge(first), selected);
        ui.backend->clearSelection();
        ui.backend->setFocusedIndex(1);
        QTRY_COMPARE(edge(first), plain);
        QCOMPARE(edge(second), focused);
    }

    void tilesDrawInsideThemselves_data() {
        QTest::addColumn<QString>("language");
        QTest::newRow("en") << "en";
        QTest::newRow("ru") << "ru"; // long day counts
        QTest::newRow("ar") << "ar"; // right to left
    }

    // A clip on each tile makes the scene graph draw every tile in a batch of its own (#962), so tiles have
    // none: what they show has to fit by itself. Every kind of tile, at every size, in the item tree and on
    // the pixels: the gaps between the photos show the page.
    void tilesDrawInsideThemselves() {
        QFETCH(QString, language);
        const auto seed = [](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !addICloudSource(db))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            const QList<QSize> shapes = {{96, 72}, {400, 100}, {100, 400}}; // ordinary, panorama, tall
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 72; ++i) {
                const QSize shape = shapes.at(i % 3);
                chitra::LightAsset a = photo(QStringLiteral("t%1").arg(i), QDate(2026, 12, 15), i);
                a.width = shape.width();
                a.height = shape.height();
                a.flags = std::array{chitra::FlagNone, chitra::FlagVideo, chitra::FlagNone /* live, below */, chitra::FlagFavorite}[i / 3 % 4];
                if (i % 5 == 0)
                    a.flags |= chitra::FlagFavorite;
                if (i % 4 != 3) { // the others keep their placeholder
                    const QString path = QDir(rootDir).filePath(QStringLiteral("shape-%1.png").arg(i % 3));
                    if (!saveSolidPng(path, QColor("#208050"), shape.width(), shape.height()))
                        return false;
                    if (a.isVideo()) { // seedAssets caches a video's file as the video, and no poster
                        a.thumbChecksum = "poster-" + a.assetId;
                        if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", fixtures::readFile(path)).isEmpty())
                            return false;
                    } else {
                        files.insert(a.assetId, path);
                    }
                }
                assets.push_back(a);
            }
            const qint64 expiry = QDateTime(QDate::currentDate().addDays(28), QTime(12, 0)).toMSecsSinceEpoch();
            return fixtures::seedAssets(db, "icloud", assets, files)
                && execCatalog(dataDir,
                    "UPDATE assets SET duration_ms = 39599000 WHERE master_id IN (SELECT master_id FROM masters WHERE item_type = 'video');" // 10:59:59
                    "UPDATE assets SET is_live_photo = 1 WHERE substr(asset_id, 2) / 3 % 4 = 2;"
                    "UPDATE sources SET last_opened_epoch_ms = 1000;"
                    "UPDATE assets SET added_epoch_ms = CASE WHEN substr(asset_id, 2) % 7 = 0 THEN 2000 ELSE 500 END;"
                    "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1, expunge_epoch_ms = " + QByteArray::number(expiry)
                    + " WHERE substr(asset_id, 2) + 0 >= 36;");
        };
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("tile-bounds-" + language, language, false, seed));
        QVERIFY(keepNewPhotosUnseen(ui.window));
        auto *gridArea = named(ui.root, "gridArea");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(gridArea && grid);
        const QColor page = ui.theme->background();
        // These float over the grid.
        const QList<QQuickItem *> labels = {named(ui.root, "gridZoomHud"), named(ui.root, "denseDatePill")};
        QVERIFY(!labels.contains(nullptr));

        QSet<QString> drawn; // the kinds of content the checks below have seen
        // What a tile shows beyond its own edges, and tiles that clip.
        const auto outside = [&](QQuickItem *tile) {
            QStringList wrong;
            if (tile->clip())
                wrong << "clips";
            const std::function<void(QQuickItem *)> visit = [&](QQuickItem *item) {
                for (QQuickItem *child : item->childItems()) {
                    if (!child->isVisible() || child->opacity() <= 0)
                        continue;
                    // A text draws its content, which can be larger than the item. A Loader draws nothing
                    // itself, and an emptied one keeps the size of what it held.
                    const qreal w = qMax(child->width(), child->property("contentWidth").toReal());
                    const qreal h = child->height();
                    const QRectF area = child->mapRectToItem(tile, QRectF((child->width() - w) / 2, 0, w, h));
                    if (!area.isEmpty() && !child->property("sourceComponent").isValid()
                        && !tile->boundingRect().adjusted(-0.01, -0.01, 0.01, 0.01).contains(area))
                        wrong << QStringLiteral("%1 at %2,%3 %4x%5").arg(child->objectName().isEmpty()
                                     ? QString::fromLatin1(child->metaObject()->className()) : child->objectName())
                                     .arg(area.x()).arg(area.y()).arg(area.width()).arg(area.height());
                    if (!child->objectName().isEmpty())
                        drawn.insert(child->objectName());
                    visit(child);
                }
            };
            visit(tile);
            return wrong;
        };
        const auto check = [&](const QString &where) {
            QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
            QString wrong;
            QTRY_VERIFY2(([&] {
                wrong.clear();
                const QImage frame = grabScene(ui.window);
                const qreal gap = gridArea->property("tileGap").toReal();
                QList<QQuickItem *> tiles;
                findItem(grid, [&](QQuickItem *i) {
                    if (i->property("compositeKey").isValid() && i->property("isFocused").isValid() && inViewport(i, grid))
                        tiles << i;
                    return false;
                });
                if (tiles.isEmpty())
                    return false;
                for (QQuickItem *tile : tiles) {
                    const QString key = tile->property("compositeKey").toString();
                    // A photo still loading at this size draws nothing yet, or what it was before.
                    auto *thumb = named(tile, "tileThumbnail");
                    if (key.mid(8).toInt() % 4 != 3
                        && (!thumb || thumb->property("status").toInt() != 1 || thumb->opacity() < 1
                            || thumb->property("renderedKey").toString() != key))
                        wrong += key + ": not loaded; ";
                    for (const QString &what : outside(tile))
                        wrong += key + ": " + what + "; ";
                    const QRectF r = tile->mapRectToScene(tile->boundingRect());
                    for (qreal at = 0.05; at < 1; at += 0.1) {
                        for (const QPointF &p : {QPointF(r.right() + gap / 2, r.y() + r.height() * at),
                                                 QPointF(r.x() + r.width() * at, r.bottom() + gap / 2)}) {
                            const QPoint px = (p * frame.devicePixelRatio()).toPoint();
                            const bool covered = std::any_of(labels.begin(), labels.end(), [&](QQuickItem *label) {
                                return label->isVisible() && sceneRect(label).contains(p);
                            });
                            if (!covered && sceneRect(grid).contains(p) && frame.rect().contains(px) && frame.pixelColor(px) != page)
                                wrong += QStringLiteral("%1: %2 in the gap at %3,%4; ").arg(key, frame.pixelColor(px).name())
                                             .arg(p.x() - r.x()).arg(p.y() - r.y());
                        }
                    }
                }
                return wrong.isEmpty();
            })(), qPrintable(QStringLiteral("%1, tiles of %2 px: %3").arg(where).arg(gridArea->property("tileSize").toInt()).arg(wrong.left(1500))));
        };
        const auto everySize = [&](const QString &where) {
            QSet<int> tiers;
            for (int step = 0; step < 14; ++step)
                pressChar(ui.window, '+');
            for (;;) {
                tiers.insert(gridArea->property("chromeTier").toInt());
                check(where);
                if (QTest::currentTestFailed())
                    return;
                const int columns = gridArea->property("computedColumns").toInt();
                if (columns >= gridArea->property("maxColumns").toInt())
                    break; // one step more opens Months
                pressChar(ui.window, '-');
                QTRY_VERIFY(gridArea->property("computedColumns").toInt() > columns);
            }
            QCOMPARE(tiers, QSet<int>({0, 1, 2}));
        };

        for (const char *view : {"days", "all"}) {
            ui.backend->setGridGranularity(view);
            QTRY_VERIFY(ui.visibleTile("icloud|t0"));
            ui.backend->clearSelection();
            for (int i = 1; i < 36; i += 2)
                ui.backend->toggleSelected(i);
            ui.backend->setFocusedIndex(2);
            everySize(view);
            if (QTest::currentTestFailed())
                return;
        }
        ui.backend->clearSelection();
        ui.backend->setView("deleted");
        QTRY_VERIFY(ui.visibleTile("icloud|t36"));
        everySize("deleted");
        if (QTest::currentTestFailed())
            return;
        for (const char *kind : {"tileThumbnail", "tilePhotoPlaceholder", "tileMediaOverlay", "tileKindBadge",
                                 "tileFavoriteBadge", "tileNewDot", "tileDaysLeftBadge"})
            QVERIFY2(drawn.contains(kind), kind);
        // The placeholders' photos aren't downloaded, on purpose.
        ui.warnings.removeIf([](const QString &w) { return w.contains("QML LoadingThumbnail: "); });
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Day headers build no tiles, and a tile row reused as a header and back shows its own photos.
    void dayHeadersBuildNoTiles() {
        UiHarness ui;
        QVERIFY(ui.init("day-headers", "en", false, seedMultiYearCatalog));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        auto *grid = named(ui.root, "gridList");
        const auto rows = [&] {
            QList<QQuickItem *> out;
            for (QQuickItem *row : grid->property("contentItem").value<QQuickItem *>()->childItems())
                if (row->property("isHeader").isValid() && row->isVisible())
                    out << row;
            return out;
        };
        const auto tilesOf = [](QQuickItem *row) {
            QList<QQuickItem *> out;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (item->property("compositeKey").isValid())
                    out << item;
                else
                    for (QQuickItem *child : item->childItems())
                        walk(child);
            };
            walk(row);
            return out;
        };
        int headers = 0;
        for (QQuickItem *row : rows()) {
            const bool header = row->property("isHeader").toBool();
            headers += header;
            QCOMPARE(tilesOf(row).isEmpty(), header);
        }
        QVERIFY(headers > 0);

        // Column changes and scrolling turn headers into tile rows and back.
        auto *model = ui.backend->rowModel();
        auto *area = named(ui.root, "gridArea");
        QVERIFY(area);
        const auto check = [&] {
            settle(ui.window);
            for (QQuickItem *row : rows()) {
                const int shown = row->property("isHeader").toBool() ? 0 : row->property("rowTileCount").toInt();
                int visible = 0;
                for (QQuickItem *tile : tilesOf(row)) {
                    if (!tile->isVisible())
                        continue;
                    ++visible;
                    QCOMPARE(tile->property("compositeKey").toString(),
                             model->compositeKeyAt(tile->property("flatIdx").toInt()));
                }
                QCOMPARE(visible, shown);
            }
        };
        check();
        for (const int width : {760, 1280, 980}) {
            const int before = model->columns();
            ui.window->resize(width, 740);
            QTRY_VERIFY(model->columns() != before);
            check();
            for (const qreal y : {900.0, 2500.0, 0.0}) {
                grid->setProperty("contentY", grid->property("originY").toReal() + y);
                check();
            }
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // An arriving thumbnail reaches the tile that shows its photo and no other, also after the
    // view has handed that tile another photo.
    void thumbnailArrivalsReachOnlyTheirTile() {
        UiHarness ui;
        QVERIFY(ui.init("thumb-arrivals", "en", false, seedMultiYearCatalog));
        const QString key = QStringLiteral("icloud|2026-12-1");
        QTRY_VERIFY(ui.visibleTile(key));
        auto *grid = named(ui.root, "gridList");
        const auto retries = [&] {
            QStringList out;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (item->property("previewRetryRev").toInt() > 0)
                    out << item->property("compositeKey").toString();
                for (QQuickItem *child : item->childItems())
                    walk(child);
            };
            walk(grid);
            return out;
        };
        // Drawn sharp, a tile has no preview up, so an arrival asks for it again.
        QTRY_COMPARE(named(ui.visibleTile(key), "tileThumbnail")->opacity(), 1.0);
        QCOMPARE(retries(), QStringList());
        emit ui.backend->assetThumbReady("icloud|not-on-screen");
        QCOMPARE(retries(), QStringList());
        emit ui.backend->assetThumbReady(key);
        QCOMPARE(retries(), QStringList{key});

        // Scrolled away: whichever photos its tile shows now, the old one's arrival is not theirs.
        grid->setProperty("contentY", grid->property("originY").toReal() + 3000);
        settle(ui.window);
        QVERIFY(!ui.visibleTile(key));
        const QStringList before = retries();
        emit ui.backend->assetThumbReady(key);
        QCOMPARE(retries(), before);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A refreshed row hands its tiles their data again. Only what differs may reach the bindings
    // that draw a tile.
    void refreshedRowsRedrawOnlyWhatChanged() {
        UiHarness ui;
        QVERIFY(ui.init("tile-refresh", "en", false, seedMultiYearCatalog));
        const QString key = QStringLiteral("icloud|2026-12-1");
        QTRY_VERIFY(ui.visibleTile(key));
        auto *tile = ui.visibleTile(key);
        auto *model = ui.backend->rowModel();
        QCOMPARE(tile->property("thumbUrl"), model->assetAt(tile->property("flatIdx").toInt()).value("thumbUrl"));

        QSignalSpy data(tile, SIGNAL(tileDataChanged()));
        QSignalSpy favorite(tile, SIGNAL(isFavoriteChanged()));
        std::vector<std::unique_ptr<QSignalSpy>> quiet;
        for (const char *signal : {SIGNAL(flatIdxChanged()), SIGNAL(compositeKeyChanged()), SIGNAL(thumbUrlChanged()),
                                   SIGNAL(isVideoChanged()), SIGNAL(isLivePhotoChanged()), SIGNAL(isNewChanged()),
                                   SIGNAL(durationTextChanged()), SIGNAL(uploadIdChanged())}) {
            quiet.push_back(std::make_unique<QSignalSpy>(tile, signal));
            QVERIFY2(quiet.back()->isValid(), signal);
        }
        quiet.push_back(std::make_unique<QSignalSpy>(named(tile, "tileThumbnail"), SIGNAL(sourceChanged(QUrl))));
        QVERIFY(quiet.back()->isValid() && data.isValid() && favorite.isValid());

        model->reformatLabels(); // refreshes every row
        QCOMPARE(data.count(), 1);
        QCOMPARE(favorite.count(), 0);
        model->setFavoriteOverrides({model->locatorAt(tile->property("flatIdx").toInt()).key}, true);
        QCOMPARE(favorite.count(), 1);
        QVERIFY(tile->property("isFavorite").toBool());
        for (const auto &spy : quiet)
            QCOMPARE(spy->count(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void gridPreviewSurvivesCorruptThumbnailAndRecovers() {
        UiHarness ui;
        QString corrupt;
        const auto seed = [&corrupt](const QString &data, const QString &root) {
            if (!seedCappedICloud(data, root))
                return false;
            // This case isolates decode failure, rather than racing a startup
            // cap pass that intentionally removes this newly reintroduced file.
            QSettings settings(QDir(data).filePath("settings.ini"), QSettings::IniFormat);
            settings.remove("cache/limit_gb");
            settings.sync();
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            corrupt = cache.storeBytes("t-old-0", chitra::CacheTier::Thumb, "jpg", "broken thumbnail");
            return !corrupt.isEmpty();
        };
        QVERIFY(ui.init("preview-corrupt", "en", false, seed));
        auto *tile = ui.visibleTile("icloud|old-0");
        QVERIFY(tile);
        auto *image = named(tile, "tileThumbnail");
        QVERIFY(image);
        QTRY_COMPARE(image->property("status").toInt(), 3); // failed sharp decode keeps the preview
        ui.verifyTileRenderedColor("icloud|old-0", isBluePixel, "preview remains after corrupt thumbnail decode");
        QVERIFY(saveSolidPng(corrupt, QColor("#d02040")));
        // The production signal for repaired/downloaded pixels; no input handler is invoked.
        ui.backend->assetThumbReady("icloud|old-0");
        QTRY_COMPARE(image->property("status").toInt(), 1);
        QTRY_COMPARE(image->opacity(), 1.0);
        ui.verifyTileRenderedColor("icloud|old-0", isRedPixel, "repaired thumbnail replaces preview");
    }

    // The same for a thumbnail that arrives while the tile is waiting: pixels that can't be
    // decoded must leave the preview alone and a later arrival must replace it (#124).
    void arrivedThumbnailThatCannotBeDecodedKeepsPreviewAndRecovers() {
        UiHarness ui;
        const QString blue = ui.dir.filePath("blue.png"), red = ui.dir.filePath("red.png");
        const QString broken = ui.dir.filePath("broken.png"), repair = ui.dir.filePath("repair");
        QVERIFY(saveSolidPng(blue, QColor("#2050d0")));
        QVERIFY(saveSolidPng(red, QColor("#d02040")));
        QVERIFY(writeFile(broken, "broken thumbnail"));
        // Keeps reading while it waits: tiles ask one by one, in any order.
        const QString mock = fakeSidecar(ui.dir.path(), kDeliverThumb + R"PY(
lock, unrepaired, repair = threading.Lock(), [], here / 'repair'
def mend():
    while not repair.exists():
        time.sleep(0.01)
    with lock:
        for aid in unrepaired:
            deliver(aid, here / 'red.png')
def fetch(msg):
    if msg['tier'] == 'thumb':
        with lock:
            for aid in msg['asset_ids']:
                repaired = repair.exists()
                deliver(aid, here / ('red.png' if repaired else 'broken.png'))
                if not repaired:
                    unrepaired.append(aid)
threading.Thread(target=mend, daemon=True).start()
serve(auth_resume=lambda msg: auth(apple_id=''), fetch_assets=fetch)
)PY");
        QVERIFY(!mock.isEmpty());
        const auto seed = [&blue](const QString &data, const QString &root) {
            if (!seedCappedICloud(data, root))
                return false;
            QSettings settings(QDir(data).filePath("settings.ini"), QSettings::IniFormat);
            settings.remove("cache/limit_gb"); // the cap would remove the repaired file again
            settings.sync();
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            return !cache.ensurePreview("t-old-0", blue).isEmpty();
        };
        QVERIFY(ui.init("preview-broken-arrival", "en", false, seed, mock, true));
        auto *tile = ui.visibleTile("icloud|old-0");
        QVERIFY(tile);
        auto *image = named(tile, "tileThumbnail");
        QVERIFY(image);
        QTRY_COMPARE(image->property("status").toInt(), 3);
        ui.verifyTileRenderedColor("icloud|old-0", isBluePixel, "preview remains after a broken thumbnail arrives");
        QVERIFY(writeFile(repair, "ready"));
        QTRY_COMPARE(image->property("status").toInt(), 1);
        QTRY_COMPARE(image->opacity(), 1.0);
        ui.verifyTileRenderedColor("icloud|old-0", isRedPixel, "the next arrival replaces the preview");
    }

    void compressedYearKeepsPreviewOffline() {
        UiHarness ui;
        QVERIFY(ui.init("preview-years-offline", "en", false, seedCappedICloud));
        click(ui.window, named(ui.root, "granularity_years"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        auto *card = named(ui.root, "yearCard_2015");
        QTRY_VERIFY(card != nullptr);
        auto *hero = findItem(card, [](QQuickItem *item) {
            return item->property("compositeKey").toString().startsWith("icloud|old-");
        });
        QVERIFY(hero);
        QTRY_VERIFY(named(hero, "heroPreview"));
        auto *preview = named(hero, "heroPreview");
        QTRY_VERIFY(preview->property("hasPreview").toBool());
        ui.window->update();
        QTest::qWait(50);
        const QImage frame = grabScene(ui.window);
        const QPointF point = hero->mapToScene(QPointF(hero->width() / 2, hero->height() / 2));
        const QPoint pixel = (point * frame.devicePixelRatio()).toPoint();
        QVERIFY(frame.rect().contains(pixel));
        QVERIFY(isBluePixel(frame.pixelColor(pixel)));
    }

    // Offline: an evicted thumbnail retains its known preview pixels, with no retry loop.
    void thumbnailCapOfflineKeepsPreviewWithoutRetrying() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("thumbnail-cap-offline", "en", false, seedCappedICloud));
        ui.verifyTileRenderedColor("icloud|new-0", isGreenPixel, "kept 2026 thumbnail, offline");

        auto failures = [&] {
            int n = 0;
            for (const QString &line : ui.backend->debugLogs())
                n += line.contains("Download failed (icloud|old-") ? 1 : 0;
            return n;
        };
        for (int i = 0; i < 4; ++i) {
            const QString key = QString("icloud|old-%1").arg(i);
            QTRY_VERIFY(ui.visibleTile(key) != nullptr);
            auto *tile = ui.visibleTile(key);
            auto *image = named(tile, "tileThumbnail");
            QVERIFY(image);
            QTRY_COMPARE(image->property("status").toInt(), 3); // sharp image is unavailable
            ui.verifyTileRenderedColor(key, isBluePixel, "retained preview survives offline thumbnail miss");
            QVERIFY(!named(tile, "tilePhotoPlaceholder"));
        }
        // Each tile asks while the initial layout settles (on offscreen at most twice as
        // sourceSize settles once; on a live tiling compositor the window may animate across
        // several configure widths on map), then never again.
        QTRY_VERIFY(failures() >= 4);
        QTest::qWait(500);
        const int settled = failures();
        const int maxInitialSettled = isOffscreenPlatform() ? 8 : 40;
        QVERIFY2(settled <= maxInitialSettled, qPrintable(QString::number(settled)));
        const int warningsAfter = ui.warnings.size();
        QTest::qWait(1500);
        QCOMPARE(failures(), settled); // no retry loop
        QCOMPARE(ui.warnings.size(), warningsAfter);
        for (const QString &warning : std::as_const(ui.warnings))
            QVERIFY2(warning.contains("This photo isn’t downloaded, and iCloud can’t be reached."), qPrintable(warning));
    }

    // 7. Large-library scale fixture (release / CHITRA_QA_SCALE=1):
    //    25,000 items across 120 uneven months (~5,000+ mixed-height ListView rows).
    //    Verifies scrubber accuracy across distant months and Favorites view without drift.
    void largeLibraryScrubberScale() {
        if (qEnvironmentVariable("CHITRA_QA_MATRIX") != QLatin1String("full")
            && qEnvironmentVariable("CHITRA_QA_SCALE") != QLatin1String("1")) {
            QSKIP("Large-library scale UI fixture runs in release profile (CHITRA_QA_MATRIX=full or CHITRA_QA_SCALE=1)");
        }

        auto seedLargeCatalog = [](const QString &dataDir, const QString &rootDir) {
            const QString greenPath = QDir(rootDir).filePath("green.png");
            const QString redPath = QDir(rootDir).filePath("red.png");
            const QString bluePath = QDir(rootDir).filePath("blue.png");
            const QString yellowPath = QDir(rootDir).filePath("yellow.png");
            if (!saveSolidPng(greenPath, QColor("#208050"))
                || !saveSolidPng(redPath, QColor("#d02040"))
                || !saveSolidPng(bluePath, QColor("#2050d0"))
                || !saveSolidPng(yellowPath, QColor("#e0c020")))
                return false;

            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::SourceInfo source;
            source.sourceId = "icloud";
            source.kind = "icloud";
            source.label = "Scale 25k";
            source.configJson = "{}";
            if (!db.upsertSource(source))
                return false;

            // 25,000 uneven items spanning 2017-01 through 2026-12 (120 months):
            // mix of dense trip bursts (60-90 items on one day) and sparse 1-3 item days.
            QVector<chitra::LightAsset> assets;
            assets.reserve(25000);
            int remaining = 25000;
            QDate month(2017, 1, 1);
            for (int m = 0; m < 120 && remaining > 0; ++m, month = month.addMonths(1)) {
                const int monthsLeft = 120 - m;
                const int baseTarget = (m % 5 == 0) ? 310 : ((m % 3 == 0) ? 140 : 195);
                const int countForMonth = (monthsLeft == 1) ? remaining : qMin(remaining - (monthsLeft - 1) * 10, baseTarget);
                QString path = greenPath;
                if (month.year() == 2019 && month.month() == 3)
                    path = redPath;
                else if (month.year() == 2022 && month.month() == 8)
                    path = bluePath;
                else if (month.year() == 2017 && month.month() == 11)
                    path = yellowPath;

                const QString prefix = month.toString("yyyy-MM");
                for (int i = 0; i < countForMonth; ++i) {
                    // Uneven day distribution: first 40% burst on day 22, rest spread across days 1..20.
                    const int day = (i < countForMonth * 2 / 5) ? 22 : (1 + (i % 20));
                    const QDate d(month.year(), month.month(), day);
                    chitra::LightAsset a;
                    a.sourceId = source.sourceId;
                    a.assetId = prefix + "-" + QString::number(i);
                    a.filename = a.assetId + ".png";
                    a.thumbChecksum = QFileInfo(path).completeBaseName(); // one cached thumbnail per color
                    a.localDay = d.year() * 10000 + d.month() * 100 + d.day();
                    a.captureEpochMs = QDateTime(d, QTime(18, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000LL;
                    a.flags = (i % 10 == 0) ? chitra::FlagFavorite : chitra::FlagNone;
                    a.width = 96;
                    a.height = 72;
                    assets.push_back(a);
                }
                remaining -= countForMonth;
            }
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            for (const QString &path : {greenPath, redPath, bluePath, yellowPath})
                if (cache.storeBytes(QFileInfo(path).completeBaseName(), chitra::CacheTier::Thumb, "png", fixtures::readFile(path)).isEmpty())
                    return false;
            return fixtures::seedAssets(db, source.sourceId, assets);
        };

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("scale-25k", "en", false, seedLargeCatalog));
        QCOMPARE(ui.backend->totalCount(), 25000);
        QVERIFY2(ui.backend->rowModel()->rowCount() > 4000,
                 qPrintable(QStringLiteral("Expected >4000 mixed-height rows, got %1").arg(ui.backend->rowModel()->rowCount())));

        struct Target {
            int year;
            int month;
            const char *assetId;
            std::function<bool(const QColor &)> colorCheck;
            const char *label;
        };
        const QList<Target> targets = {
            {2019, 3, "icloud|2019-03-0", isRedPixel, "2019-03 red"},
            {2022, 8, "icloud|2022-08-0", isBluePixel, "2022-08 blue"},
            {2017, 11, "icloud|2017-11-0", isYellowPixel, "2017-11 yellow"},
        };

        for (const auto &t : targets) {
            auto *monthItem = ui.scrollScrubberToMonth(t.year, t.month);
            QVERIFY2(monthItem != nullptr, qPrintable(QStringLiteral("Scrubber missing %1").arg(t.label)));
            QElapsedTimer jumpTimer;
            jumpTimer.start();
            click(ui.window, monthItem);
            ui.verifyTileRenderedColor(QString::fromLatin1(t.assetId), t.colorCheck, QString::fromLatin1(t.label));
            QVERIFY2(jumpTimer.elapsed() < 4000,
                     qPrintable(QStringLiteral("Jump to %1 took %2ms").arg(t.label).arg(jumpTimer.elapsed())));
        }
        QVERIFY(ui.snapshot("2017-11"));

        // Switch to Favorites (~2,500 items) and verify March 2019 scrubber jump still hits red tile.
        click(ui.window, named(ui.root, "navFavorites"));
        // The grid keeps the old view until the new one has loaded, which drops a jump made before then.
        QVERIFY(ui.backend->favoritesCount() >= 2400);
        QTRY_COMPARE(ui.backend->totalCount(), ui.backend->favoritesCount());
        auto *favMarch = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(favMarch);
        click(ui.window, favMarch);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "Scale Favorites March 2019 red");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Found during F0.7 QA: when a view switch moved the month count across 1, the scrubber's
    // width changed the column count, setColumns re-emitted the buckets (they carry rows), and
    // the timeline's visibility, which read them, re-triggered the width: QML logged a binding
    // loop. Opening a one-month album does the same. Visibility now reads the bucket counts,
    // which a column change never touches.
    void scrubberHasNoBindingLoopWhenMonthCountCrossesOne() {
        UiHarness ui;
        QVERIFY(ui.init("scrubber-loop", "en", false, [](const QString &dataDir, const QString &) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!addICloudSource(db))
                return false;
            QVector<chitra::LightAsset> assets;
            for (int i = 0; i < 6; ++i) {
                chitra::LightAsset a = photo(QString("loop-%1").arg(i), i < 3 ? QDate(2026, 12, 5) : QDate(2026, 11, 5), i);
                a.filename = a.assetId + ".HEIC";
                a.flags = (i == 0) ? chitra::FlagFavorite : chitra::FlagNone;
                assets.push_back(a);
            }
            return fixtures::seedAssets(db, "icloud", assets);
        }));
        QCOMPARE(ui.backend->rowModel()->dateBuckets().size(), 2);

        click(ui.window, named(ui.root, "navFavorites"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(ui.backend->rowModel()->dateBuckets().size(), 1);
        click(ui.window, named(ui.root, "navAll"));
        QTRY_COMPARE(ui.backend->totalCount(), 6);

        // The photos have no cached thumbnails and sync is off: those image errors are expected.
        for (const QString &warning : std::as_const(ui.warnings))
            QVERIFY2(warning.contains("This photo isn’t downloaded, and iCloud can’t be reached."), qPrintable(warning));
    }

    // The viewport request covers the rows on screen even when the top or bottom probe of the
    // view falls in the gap between two rows. A top probe in the gap used to fall back to row
    // 0 and ask for every photo above the view at viewport priority; a bottom one, for 12 rows.
    void viewportPriorityLooksPastRowGaps() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString sidecar = recordingSidecar(ui.dir.path());
        QVERIFY(!sidecar.isEmpty());
        QVERIFY(ui.init("viewport-priority-gaps", "en", false, seedUncachedICloudYears, sidecar, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *grid = named(ui.root, "gridList");
        auto *timer = ui.window->findChild<QObject *>("viewportPrioTimer");
        QVERIFY(grid && timer);
        auto *content = qvariant_cast<QQuickItem *>(grid->property("contentItem"));
        QVERIFY(content);
        QTRY_VERIFY(ui.visibleTile("icloud|2025-12-0"));
        const qreal spacing = grid->property("spacing").toReal();
        const int columns = ui.backend->rowModel()->columns();
        const int perScreen = (qCeil(grid->height() / ui.visibleTile("icloud|2025-12-0")->height()) + 2) * columns;
        const auto lastHighIds = [&](int from) {
            QSet<QString> ids;
            const QList<QJsonObject> cmds = recordedCommands(sidecar).mid(from);
            for (auto it = cmds.crbegin(); it != cmds.crend(); ++it) {
                if (isThumbFetch(*it, "high")) {
                    for (const QJsonValue &id : it->value("asset_ids").toArray())
                        ids.insert(id.toString());
                    break;
                }
            }
            return ids;
        };
        QTRY_VERIFY(!lastHighIds(0).isEmpty());
        grid->setProperty("contentY", 20 * grid->height()); // a few years down
        QTRY_VERIFY(!timer->property("running").toBool());

        for (const bool top : {true, false}) {
            // A row in the middle of the view; rest the probe 2 px below its bottom edge.
            QQuickItem *row = nullptr;
            const qreal mid = grid->property("contentY").toReal() + grid->height() / 2;
            for (QQuickItem *child : content->childItems()) {
                if (child->isVisible() && child->y() <= mid && child->y() + child->height() > mid)
                    row = child;
            }
            QVERIFY(row);
            const qreal gapY = row->y() + row->height() + 2;
            QVERIFY(spacing > 2);
            const int from = int(caughtUpCommands(ui.backend.get(), sidecar, "2025-12-0").size());
            QVERIFY(from > 0);
            grid->setProperty("contentY", top ? gapY - 8 : gapY + 8 - grid->height());
            QTRY_VERIFY(!timer->property("running").toBool());
            // The lookup for the previous position may still be under way, and its request can
            // land after the marker: wait for the one that covers what is on screen now.
            QStringList missed;
            (void)QTest::qWaitFor([&] {
                const QSet<QString> ids = lastHighIds(from);
                missed.clear();
                findItem(grid, [&](QQuickItem *i) {
                    const QString key = i->property("compositeKey").toString();
                    if (key.startsWith("icloud|") && inViewport(i, grid) && !ids.contains(key.mid(7)))
                        missed << key;
                    return false;
                });
                return missed.isEmpty();
            });
            QVERIFY2(missed.isEmpty(), qPrintable("on screen but not prioritized: " + missed.join(", ")));
            const QSet<QString> asked = lastHighIds(from);
            QVERIFY2(asked.size() <= perScreen, qPrintable(QStringLiteral("%1 probe in a gap: asked for %2 photos, a "
                                                                          "screen holds at most %3")
                                                               .arg(top ? "top" : "bottom").arg(asked.size()).arg(perScreen)));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 15. Apple Photos-style compressed views: Years -> click 2019 -> Months -> click March 2019
    //     -> Days (verified by rendered red pixels), plus dense All Photos mode & shortcuts 1-4.
    void compressedViewsYearsMonthsAllPhotosDrilldown() {
        UiHarness ui;
        QVERIFY(ui.init("compressed-views", "en", false, seedMultiYearCatalog));
        QCOMPARE(ui.backend->gridGranularity(), QString("days"));
        QVERIFY(ui.backend->yearSummaries().isEmpty());

        // Switch to Years via the segmented toolbar button.
        click(ui.window, named(ui.root, "granularity_years"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        QTRY_VERIFY(named(ui.root, "yearsList") != nullptr && named(ui.root, "yearsList")->isVisible());
        QVERIFY(ui.snapshot("years-view"));

        // Jump to 2019 via the timeline rail and click the 2019 Year card to drill into Months!
        auto *yearStop = named(ui.root, "timelineYear_2019");
        QVERIFY(yearStop);
        click(ui.window, yearStop);
        QTRY_VERIFY(named(ui.root, "yearCard_2019") != nullptr
                    && inViewport(named(ui.root, "yearCard_2019"), named(ui.root, "yearsList")));
        click(ui.window, named(ui.root, "yearCard_2019"));

        // Drilling into 2019 opens Months view scrolled to 2019 with monthCard_2019_3 visible.
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_VERIFY(named(ui.root, "monthsList") != nullptr && named(ui.root, "monthsList")->isVisible());
        QTRY_VERIFY(named(ui.root, "monthCard_2019_3") != nullptr
                    && inViewport(named(ui.root, "monthCard_2019_3"), named(ui.root, "monthsList")));
        QVERIFY(ui.snapshot("months-2019"));

        // Clicking March 2019 card drills into Days view right at March 2019 (red tile pixels rendered!).
        click(ui.window, named(ui.root, "monthCard_2019_3"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "Drilldown March 2019 red");

        // Switch to dense All Photos mode via keyboard shortcut '4' -> sticky pill visible & model valid.
        pressChar(ui.window, '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        QTRY_VERIFY(ui.backend->rowModel()->denseMode());
        QTRY_VERIFY(named(ui.root, "denseDatePill") != nullptr && named(ui.root, "denseDatePill")->isVisible());

        // Keyboard shortcut '3' returns to Days and frees summary lists.
        pressChar(ui.window, '3');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QVERIFY(!ui.backend->rowModel()->denseMode());
        QVERIFY(ui.backend->yearSummaries().isEmpty());
        QVERIFY(ui.backend->monthSummaries().isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // From one of the two to the other by key: each opens at its newest photos, and the rail says so.
    void yearsAndMonthsByKeyOpenAtTheNewest() {
        UiHarness ui;
        QVERIFY(ui.init("years-months-keys", "en", false, seedMultiYearCatalog));
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail);
        pressChar(ui.window, '1');
        for (const auto &[key, list] : {std::pair{'2', "monthsList"}, {'1', "yearsList"}}) {
            QTRY_VERIFY(named(ui.root, "timelineYear_2019"));
            click(ui.window, named(ui.root, "timelineYear_2019"));
            QTRY_COMPARE(rail->property("activeYear").toInt(), 2019);
            pressChar(ui.window, key);
            QTRY_VERIFY(named(ui.root, list) && named(ui.root, list)->isVisible());
            QTRY_COMPARE(rail->property("activeYear").toInt(), 2026);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #282: grid.default_view picks the view the first frame opens in. The window is exposed
    // already in that view (no switch, which a changed signal would show), with the newest
    // photos (green fixture tiles) or the newest year and month cards in it.
    void defaultGridViewOpensDirectlyInTheChosenView_data() {
        QTest::addColumn<QByteArray>("config");
        QTest::addColumn<QString>("expected");
        QTest::newRow("unset") << QByteArray() << QString("days");
        QTest::newRow("years") << QByteArray("[grid]\ndefault_view = \"years\"\n") << QString("years");
        QTest::newRow("months") << QByteArray("[grid]\ndefault_view = \"months\"\n") << QString("months");
        QTest::newRow("days") << QByteArray("[grid]\ndefault_view = \"days\"\n") << QString("days");
        QTest::newRow("all") << QByteArray("[grid]\ndefault_view = \"all\"\n") << QString("all");
        QTest::newRow("bad-value") << QByteArray("[grid]\ndefault_view = \"weeks\"\n") << QString("days");
    }
    void defaultGridViewOpensDirectlyInTheChosenView() {
        QFETCH(QByteArray, config);
        QFETCH(QString, expected);
        UiHarness ui;
        ui.configText = config;
        QVERIFY(ui.init(QStringLiteral("default-grid-view-") + QString::fromLatin1(QTest::currentDataTag()), "en", false,
                        seedMultiYearCatalog));
        QSignalSpy switches(ui.backend.get(), &chitra::Backend::gridGranularityChanged);
        QCOMPARE(ui.backend->gridGranularity(), expected);
        QCOMPARE(ui.backend->rowModel()->denseMode(), expected == "all");
        QTRY_COMPARE(ui.backend->totalCount(), 108 * 6);
        if (expected == "years") {
            QTRY_VERIFY(named(ui.root, "yearsList") && named(ui.root, "yearsList")->isVisible());
            QTRY_VERIFY(named(ui.root, "yearCard_2026"));
        } else if (expected == "months") {
            QTRY_VERIFY(named(ui.root, "monthsList") && named(ui.root, "monthsList")->isVisible());
            QTRY_VERIFY(named(ui.root, "monthCard_2026_12"));
        } else {
            // The newest photo, by identity and by rendered pixels.
            ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest photo, green");
        }
        auto *active = named(ui.root, "granularity_" + expected);
        QVERIFY(active && active->property("isActive").toBool());
        QTest::qWait(150);
        QVERIFY2(switches.isEmpty(), "the view switched after the first frame");
        // Switching in the window is for the session only.
        pressChar(ui.window, expected == "years" ? '3' : '1');
        QTRY_VERIFY(ui.backend->gridGranularity() != expected);
        QFile saved(ui.dir.filePath("config/chitra/config.toml"));
        QCOMPARE(saved.open(QIODevice::ReadOnly) ? saved.readAll() : QByteArray(), config);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // F1.17: grid tiles say what they are (kind, day, favorite, selected) and expose their
    // focus and selection, but only while a screen reader listens; every control a pointer
    // can operate has a name in the main views, popups and dialogs.
    void accessibleNamesCoverTilesAndControls() {
        UiHarness ui;
        QVERIFY(ui.init("a11y-names", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        const auto tileIface = [&](const QString &key) {
            QQuickItem *tile = ui.visibleTile(key);
            return tile ? QAccessible::queryAccessibleInterface(tile) : nullptr;
        };
        const QString day = ui.backend->rowModel()->dayLabel(20261215); // the grid's own heading
        QVERIFY(!day.isEmpty());

        // Nobody listening: tiles format no names while they scroll.
        QVERIFY(tileIface("icloud|2026-12-0"));
        QCOMPARE(tileIface("icloud|2026-12-0")->text(QAccessible::Name), QString());

        QAccessible::setActive(true);
        const auto inactive = qScopeGuard([] { QAccessible::setActive(false); });
        QTRY_COMPARE(tileIface("icloud|2026-12-0")->text(QAccessible::Name), "Photo, " + day + ", favorite");
        QAccessibleInterface *first = tileIface("icloud|2026-12-0");
        QCOMPARE(first->role(), QAccessible::ListItem);
        QVERIFY(first->state().focusable && first->state().selectable);
        QCOMPARE(ui.backend->focusedIndex(), 0);
        QVERIFY(first->state().focused);
        QVERIFY(!first->state().selected);
        QCOMPARE(tileIface("icloud|2026-12-1")->text(QAccessible::Name), "Photo, " + day);
        QVERIFY(!tileIface("icloud|2026-12-1")->state().focused);

        pressChar(ui.window, 'X');
        QTRY_COMPARE(tileIface("icloud|2026-12-0")->text(QAccessible::Name), "Photo, " + day + ", favorite, selected");
        QVERIFY(tileIface("icloud|2026-12-0")->state().selected);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!tileIface("icloud|2026-12-0")->state().selected);

        // The screen reader's focus action moves the grid's focus, and keys then act on that photo.
        const auto focusedKey = [&] {
            return ui.backend->rowModel()->assetAt(ui.backend->focusedIndex()).value("compositeKey").toString();
        };
        tileIface("icloud|2026-12-2")->actionInterface()->doAction(QAccessibleActionInterface::setFocusAction());
        QTRY_COMPARE(focusedKey(), QString("icloud|2026-12-2"));
        QVERIFY(tileIface("icloud|2026-12-2")->state().focused);
        QVERIFY(!tileIface("icloud|2026-12-0")->state().focused);
        QVERIFY(named(ui.root, "gridArea")->hasActiveFocus());
        pressChar(ui.window, 'X');
        QTRY_VERIFY(tileIface("icloud|2026-12-2")->state().selected);
        QVERIFY(!tileIface("icloud|2026-12-0")->state().selected);
        QCOMPARE(ui.backend->selectedCount(), 1);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(ui.backend->selectedCount(), 0);

        // The screen reader's press opens the photo.
        tileIface("icloud|2026-12-1")->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|2026-12-1"));
        auto *canvas = QAccessible::queryAccessibleInterface(named(ui.root, "viewerCanvas"));
        QVERIFY(canvas);
        QCOMPARE(canvas->role(), QAccessible::Graphic);
        QCOMPARE(canvas->text(QAccessible::Name), "Photo, " + day);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        const auto audit = [&](const QString &state) {
            settle(ui.window);
            const QStringList gaps = unnamedControls(ui.root);
            QVERIFY2(gaps.isEmpty(), qPrintable(state + ": no accessible name for\n  " + gaps.join("\n  ")));
        };
        audit("grid");
        pressChar(ui.window, 'I');
        QTRY_VERIFY(named(ui.root, "infoPanel") && named(ui.root, "infoPanel")->isVisible());
        audit("info drawer");
        pressChar(ui.window, 'I');
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(ui.window->findChild<QObject *>("contextMenu")->property("opened").toBool());
        audit("context menu");
        pressKey(ui.window, Qt::Key_Escape);
        for (const char *popupName : {"help", "debugDialog", "preferencesDialog", "aboutDialog", "signOutDialog", "applicationMenu", "signInDialog",
                                       "twoFactorDialog", "accountDialog", "uploadConfirmDialog", "albumProposalDialog", "albumPickerDialog", "deleteDialog",
                                       "deleteAlbumDialog", "renameAlbumDialog",
                                       "removePostsDialog"}) {
            auto *popup = ui.window->findChild<QObject *>(popupName);
            QVERIFY2(popup, popupName);
            QMetaObject::invokeMethod(popup, "open");
            QTRY_VERIFY2(popup->property("opened").toBool(), popupName);
            audit(QString::fromLatin1(popupName));
            QMetaObject::invokeMethod(popup, "close");
            QTRY_VERIFY2(!popup->property("visible").toBool(), popupName);
        }
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        audit("viewer");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        pressChar(ui.window, 'P');
        QTRY_VERIFY(named(ui.root, "mapView") && named(ui.root, "mapView")->isVisible());
        audit("map");
        pressChar(ui.window, 'P');
        QTRY_VERIFY(!named(ui.root, "mapView") || !named(ui.root, "mapView")->isVisible());
        for (char view : {'2', '1'}) {
            pressChar(ui.window, view);
            QTRY_COMPARE(ui.backend->gridGranularity(), QString(view == '2' ? "months" : "years"));
            audit(view == '2' ? "months" : "years");
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // F1.17: g g / G go to the top and bottom, [ and ] to the month above or below, Ctrl+A
    // selects the whole view; each is off where it makes no sense. Checked by photo identity.
    void keyboardJumpsAndSelectAll() {
        QTemporaryDir script;
        UiHarness ui;
        QVERIFY(ui.init("keys-jumps", "en", false, seedMultiYearCatalog, catalogBatchSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        const auto focusedKey = [&] { return ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()); };
        const auto landsOn = [&](const QString &key) {
            QTRY_COMPARE(focusedKey(), key);
            QTRY_VERIFY2(ui.visibleTile(key), qPrintable(key + " is not on screen"));
        };
        QCOMPARE(focusedKey(), QString("icloud|2026-12-0"));

        pressKey(ui.window, Qt::Key_BracketRight);
        landsOn("icloud|2026-11-0");
        pressKey(ui.window, Qt::Key_Right);
        pressKey(ui.window, Qt::Key_Right);
        landsOn("icloud|2026-11-2");
        pressKey(ui.window, Qt::Key_BracketLeft); // from inside November: the month above
        landsOn("icloud|2026-12-0");
        pressKey(ui.window, Qt::Key_BracketLeft); // nothing above the newest month
        QTest::qWait(50);
        QCOMPARE(focusedKey(), QString("icloud|2026-12-0"));
        for (int i = 0; i < 3; ++i)
            pressKey(ui.window, Qt::Key_BracketRight);
        landsOn("icloud|2026-09-0");

        pressKey(ui.window, Qt::Key_G, Qt::ShiftModifier);
        landsOn("icloud|2018-01-5");
        pressKey(ui.window, Qt::Key_BracketRight); // nothing below the oldest month
        QTest::qWait(50);
        QCOMPARE(focusedKey(), QString("icloud|2018-01-5"));
        pressKey(ui.window, Qt::Key_BracketLeft);
        landsOn("icloud|2018-02-0");

        // Two g's more than a second apart are not g g; the next quick one is.
        pressKey(ui.window, Qt::Key_G);
        QTest::qWait(1100);
        pressKey(ui.window, Qt::Key_G);
        QTest::qWait(50);
        QCOMPARE(focusedKey(), QString("icloud|2018-02-0"));
        pressKey(ui.window, Qt::Key_G);
        landsOn("icloud|2026-12-0");
        // Moving in between cancels it: g, Right, g stays put, and that g starts a new g g.
        pressKey(ui.window, Qt::Key_G);
        pressKey(ui.window, Qt::Key_Right);
        landsOn("icloud|2026-12-1");
        pressKey(ui.window, Qt::Key_G);
        QTest::qWait(50);
        QCOMPARE(focusedKey(), QString("icloud|2026-12-1"));
        pressKey(ui.window, Qt::Key_G);
        landsOn("icloud|2026-12-0");
        // So does moving the keyboard focus: g, Tab, g stays put too.
        pressKey(ui.window, Qt::Key_Right);
        landsOn("icloud|2026-12-1");
        QQuickItem *grid = named(ui.root, "gridArea");
        grid->forceActiveFocus(Qt::OtherFocusReason);
        QVERIFY(grid->hasActiveFocus());
        pressKey(ui.window, Qt::Key_G);
        pressKey(ui.window, Qt::Key_Tab);
        QTRY_VERIFY(!grid->hasActiveFocus());
        QVERIFY(!ui.window->property("typing").toBool()); // the second g still reaches the shortcut
        pressKey(ui.window, Qt::Key_G);
        QTest::qWait(50);
        QCOMPARE(focusedKey(), QString("icloud|2026-12-1"));
        grid->forceActiveFocus(Qt::OtherFocusReason);
        pressKey(ui.window, Qt::Key_G);
        pressKey(ui.window, Qt::Key_G);
        landsOn("icloud|2026-12-0");

        // Ctrl+A selects the view; X takes the focused photo out; Esc clears.
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->selectedCount(), 648);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0")->property("isTileSelected").toBool());
        QVERIFY(ui.visibleTile("icloud|2026-12-1")->property("isTileSelected").toBool());
        QVERIFY(ui.backend->isSelected(647));
        pressChar(ui.window, 'X');
        QTRY_COMPARE(ui.backend->selectedCount(), 647);
        QTRY_VERIFY(!ui.visibleTile("icloud|2026-12-0")->property("isTileSelected").toBool());
        QVERIFY(ui.visibleTile("icloud|2026-12-1")->property("isTileSelected").toBool());
        // A photo that arrives meanwhile is in the view, so it is selected too; the one taken out stays out.
        QVERIFY(addNewestPhoto(ui.dir.filePath("data"), "arrived", 16, 3000));
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->totalCount(), 649);
        QTRY_VERIFY(ui.visibleTile("icloud|arrived") && ui.visibleTile("icloud|arrived")->property("isTileSelected").toBool());
        QCOMPARE(ui.backend->selectedCount(), 648);
        QVERIFY(!ui.visibleTile("icloud|2026-12-0")->property("isTileSelected").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(ui.backend->selectedCount(), 0);
        QTRY_VERIFY(!ui.visibleTile("icloud|2026-12-1")->property("isTileSelected").toBool());
        pressKey(ui.window, Qt::Key_Home);
        landsOn("icloud|arrived");
        pressKey(ui.window, Qt::Key_Right);
        landsOn("icloud|2026-12-0");

        // In All, rows run across months: ] still lands on the month's first photo.
        pressChar(ui.window, '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        pressKey(ui.window, Qt::Key_BracketRight);
        landsOn("icloud|2026-11-0");
        pressKey(ui.window, Qt::Key_BracketRight);
        landsOn("icloud|2026-10-0");
        pressChar(ui.window, '3');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));


        // Off in the viewer, Places, Years/Months, dialogs and while typing.
        const auto keysDoNothing = [&](const char *where) {
            const QString before = focusedKey();
            pressKey(ui.window, Qt::Key_BracketRight);
            pressKey(ui.window, Qt::Key_BracketLeft);
            pressKey(ui.window, Qt::Key_G, Qt::ShiftModifier);
            pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
            QTest::qWait(50);
            QVERIFY2(focusedKey() == before, where);
            QVERIFY2(ui.backend->selectedCount() == 0, where);
        };
        const QString opened = focusedKey();
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        keysDoNothing("viewer");
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), opened);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        for (char view : {'2', '1'}) {
            pressChar(ui.window, view);
            QTRY_COMPARE(ui.backend->gridGranularity(), QString(view == '2' ? "months" : "years"));
            keysDoNothing(view == '2' ? "months" : "years");
        }
        pressChar(ui.window, '3');
        auto *prefs = ui.window->findChild<QObject *>("preferencesDialog");
        QMetaObject::invokeMethod(prefs, "open");
        QTRY_VERIFY(prefs->property("opened").toBool());
        keysDoNothing("preferences");
        QMetaObject::invokeMethod(prefs, "close");
        QTRY_VERIFY(!prefs->property("visible").toBool());
        pressChar(ui.window, 'P');
        QTRY_VERIFY(named(ui.root, "mapView") && named(ui.root, "mapView")->isVisible());
        keysDoNothing("places");
        auto *search = named(ui.root, "mapSearchInput");
        QVERIFY(search);
        click(ui.window, search);
        QTRY_VERIFY(search->hasActiveFocus());
        pressKey(ui.window, Qt::Key_BracketRight);
        QTRY_COMPARE(search->property("text").toString(), QString("]"));
        keysDoNothing("typing in the place search");
        pressKey(ui.window, Qt::Key_Escape);

        // The ? overlay lists them.
        pressKey(ui.window, Qt::Key_Escape);
        auto *help = ui.window->findChild<QObject *>("help");
        QMetaObject::invokeMethod(help, "open");
        QTRY_VERIFY(help->property("opened").toBool());
        const QStringList listed = shortcutKeys(ui.root);
        for (const char *keys : {"g g / G", "[ / ]", "Ctrl+A"})
            QVERIFY2(listed.contains(QLatin1String(keys)), keys);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void gridKeyboardAndCtrlWheelTileZoomWithIndependentModes() {
        UiHarness ui;
        QVERIFY(ui.init("grid-zoom-keys-wheel", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        auto *gridList = named(ui.root, "gridList");
        auto *hud = named(ui.root, "gridZoomHud");
        QVERIFY(gridArea && gridList && hud);
        gridArea->setProperty("coverSupported", false); // with a GPU, columns would change a frame later

        chitra::PhotoRowModel *model = ui.backend->rowModel();
        QSignalSpy resets(model, &QAbstractItemModel::modelReset);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        const int autoDaysCols = gridArea->property("computedColumns").toInt();
        QVERIFY(autoDaysCols >= 3);
        resets.clear();

        // Keyboard '+' enlarges tiles (fewer columns), marks zoomBusy during settle, and shows
        // the transient Ghost HUD with a keyboard-accessible Reset chip.
        pressChar(ui.window, '+');
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() < autoDaysCols);
        const int largerCols = gridArea->property("computedColumns").toInt();
        QCOMPARE(model->columns(), largerCols);
        QCOMPARE(resets.count(), 0);
        QVERIFY(ui.backend->daysTileZoom() > 1.0);
        QTRY_VERIFY(hud->isVisible());
        auto *resetBtn = named(ui.root, "gridZoomHudReset");
        QVERIFY(resetBtn && resetBtn->isVisible());
        QVERIFY(resetBtn->property("activeFocusOnTab").toBool());
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel,
                                   "top tile renders green fixture pixels after zoom in");

        // Keyboard activation (Return) on the Reset chip restores dynamic Auto (1.0).
        resetBtn->forceActiveFocus();
        QTRY_VERIFY(resetBtn->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), autoDaysCols);
        QCOMPARE(ui.backend->daysTileZoom(), 1.0);
        QCOMPARE(resets.count(), 0);

        // Ctrl++ / Ctrl+- / Ctrl+0 also resize and reset tiles without resetting the model.
        pressKey(ui.window, Qt::Key_Equal, Qt::ControlModifier);
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), largerCols);
        pressKey(ui.window, Qt::Key_Minus, Qt::ControlModifier);
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), autoDaysCols);
        QCOMPARE(resets.count(), 0);

        // Independent zoom memory: zoom Days larger, switch to All Photos ('4'), zoom All denser,
        // then switch back ('3') and confirm both modes kept their own zoom factor.
        pressChar(ui.window, '=');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), largerCols);
        const double savedDaysZoom = ui.backend->daysTileZoom();
        QVERIFY(savedDaysZoom > 1.0);

        pressChar(ui.window, '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        QCOMPARE(ui.backend->allTileZoom(), 1.0);
        const int autoAllCols = gridArea->property("computedColumns").toInt();
        resets.clear();
        // Zoom All Photos out to compact/dense tiles (< 110px) and verify adaptive chrome.
        for (int i = 0; i < 4; ++i)
            pressChar(ui.window, '-');
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() > autoAllCols);
        const int denseAllCols = gridArea->property("computedColumns").toInt();
        const double savedAllZoom = ui.backend->allTileZoom();
        QVERIFY(savedAllZoom < 1.0);
        QVERIFY(gridArea->property("chromeTier").toInt() < 2);
        QCOMPARE(resets.count(), 0);

        pressChar(ui.window, '3');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), largerCols);
        QCOMPARE(ui.backend->daysTileZoom(), savedDaysZoom);
        QCOMPARE(ui.backend->allTileZoom(), savedAllZoom);

        // '0' resets only the active mode (Days), leaving All Photos untouched.
        pressChar(ui.window, '0');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), autoDaysCols);
        QCOMPARE(ui.backend->daysTileZoom(), 1.0);
        QCOMPARE(ui.backend->allTileZoom(), savedAllZoom);
        pressChar(ui.window, '4');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), denseAllCols);
        pressChar(ui.window, '0');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), autoAllCols);
        pressChar(ui.window, '3');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));

        // Jump away from the top to March 2019 (red fixture tiles) before testing Ctrl+Wheel
        // anchoring, fractional wheel accumulation, and plain-wheel scrolling.
        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_VERIFY(!gridList->property("moving").toBool());
        QVERIFY(gridList->property("contentY").toReal() > 200.0);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 red before Ctrl+Wheel");
        resets.clear();

        auto sendCtrlWheelDelta = [&](const QPointF &pos, int angleY) {
            QWheelEvent event(pos, ui.window->mapToGlobal(pos.toPoint()), QPoint(0, 0),
                              QPoint(0, angleY), Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase,
                              false, Qt::MouseEventNotSynthesized, waylandSeatDevice());
            event.setTimestamp(QTest::lastMouseTimestamp += 10);
            QCoreApplication::sendEvent(ui.window, &event);
        };

        QQuickItem *marchTile = ui.visibleTile("icloud|2019-03-0");
        QVERIFY(marchTile);
        const QPointF marchPos = marchTile->mapToScene(QPointF(marchTile->width() / 2, marchTile->height() / 2));
        const int colsBeforeWheel = gridArea->property("computedColumns").toInt();
        // March 2019 is the only red month: red under the cursor means the photo that was
        // under it is still there, not merely somewhere on screen.
        const auto redUnderCursor = [&] {
            const QImage frame = grabScene(ui.window);
            int red = 0;
            for (int dy = -4; dy <= 4; ++dy)
                for (int dx = -4; dx <= 4; ++dx)
                    red += isRedPixel(frame.pixelColor((marchPos * frame.devicePixelRatio()).toPoint() + QPoint(dx, dy))) ? 1 : 0;
            return red > 40;
        };

        // High-resolution wheel deltas (< 120) accumulate before triggering a step:
        // 7 x 15 = 105 must not step yet; the 8th +15 reaches 120 and steps once.
        for (int i = 0; i < 7; ++i)
            sendCtrlWheelDelta(marchPos, 15);
        QCOMPARE(gridArea->property("computedColumns").toInt(), colsBeforeWheel);
        sendCtrlWheelDelta(marchPos, 15);
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() < colsBeforeWheel);
        QCOMPARE(resets.count(), 0);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel,
                                   "March 2019 tile stays anchored under cursor after Ctrl+Wheel zoom in");
        QTRY_VERIFY2(!gridArea->property("zoomBusy").toBool() && redUnderCursor(),
                     "March 2019 must stay under the cursor after Ctrl+Wheel zoom in");

        // Ctrl+Wheel down zooms back out without scrolling away from March 2019.
        sendCtrlWheelDelta(marchPos, -120);
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), colsBeforeWheel);
        QCOMPARE(resets.count(), 0);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel,
                                   "March 2019 tile stays anchored under cursor after Ctrl+Wheel zoom out");
        QTRY_VERIFY2(!gridArea->property("zoomBusy").toBool() && redUnderCursor(),
                     "March 2019 must stay under the cursor after Ctrl+Wheel zoom out");

        // A Ctrl+wheel notch that arrives while a zoom settle still scales the grid down
        // around its focal row must still zoom, even where the shrunken grid no longer
        // covers the cursor (here: its top edge). Start the settle via a synchronous
        // sendEvent (not QTest::keyClick, which pumps processEvents and can advance
        // zoomSettleAnim past visualScale < 0.95 under slow sanitizer runs, #540).
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        const QPointF gridCenter = gridArea->mapToScene(QPointF(gridArea->width() * 0.5, gridArea->height() * 0.5));
        sendCtrlWheelDelta(gridCenter, 120);
        QVERIFY(gridArea->property("zoomBusy").toBool());
        QVERIFY(gridArea->property("computedColumns").toInt() < colsBeforeWheel);
        QVERIFY(gridArea->property("visualScale").toReal() < 0.95);
        const QPointF topEdge = gridArea->mapToScene(QPointF(gridArea->width() * 0.25, 3));
        QVERIFY(!gridList->contains(gridList->mapFromScene(topEdge)));
        sendCtrlWheelDelta(topEdge, -120);
        QCOMPARE(gridArea->property("computedColumns").toInt(), colsBeforeWheel);
        QCOMPARE(resets.count(), 0);

        // Plain mouse wheel scrolls down normally from the same position.
        const qreal beforePlainWheel = gridList->property("contentY").toReal();
        waylandWheel(ui.window, gridList, -2);
        QTRY_VERIFY(gridList->property("contentY").toReal() > beforePlainWheel + 50.0);
        QCOMPARE(resets.count(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #367: a column change used to rebuild every tile of every live row (an integer
    // Repeater model), stalling the window and blanking the thumbnails. Tiles now survive.
    void gridZoomKeepsTileItemsAcrossColumnChanges() {
        UiHarness ui;
        QVERIFY(ui.init("grid-zoom-tile-reuse", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        auto *gridList = named(ui.root, "gridList");
        QVERIFY(gridArea && gridList);
        chitra::PhotoRowModel *model = ui.backend->rowModel();
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        const int cols = gridArea->property("computedColumns").toInt();
        QCOMPARE(model->tileSlots()->rowCount(), cols);

        QList<QPointer<QQuickItem>> before;
        collectNamed(gridList, "tileThumbnail", before);
        QVERIFY(before.size() >= cols);

        // Tiles showing a photo keep pixels on screen while the step hands them another
        // photo (#361): none may drop to its blank, loading state.
        QTRY_VERIFY(std::all_of(before.cbegin(), before.cend(), [](const QPointer<QQuickItem> &tile) {
            return !tile || !tile->isVisible() || tile->property("status").toInt() == 1;
        }));
        before.removeAll(QPointer<QQuickItem>());
        // On screen only: the list may recycle a row outside the viewport for another
        // part of the day, and a recycled tile starts blank by design.
        const auto onScreen = [gridList](QQuickItem *tile) {
            const qreal y = tile->mapToItem(gridList, QPointF(0, 0)).y();
            return tile->isVisible() && y >= 0 && y + tile->height() <= gridList->height();
        };
        QSet<QQuickItem *> blanked;
        QObject guard;
        for (const auto &tile : before) {
            if (onScreen(tile))
                connect(tile.data(), &QQuickItem::opacityChanged, &guard, [&blanked, item = tile.data()] {
                    if (item->opacity() < 1.0)
                        blanked.insert(item);
                });
        }

        // Zoom out one step: more columns. Every existing tile is kept.
        pressChar(ui.window, '-');
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() > cols);
        const int moreCols = gridArea->property("computedColumns").toInt();
        QCOMPARE(model->tileSlots()->rowCount(), moreCols);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        // The ListView may still let go of a row as the view re-anchors; the old code
        // lost every tile.
        int gone = 0;
        for (const auto &tile : before)
            gone += tile ? 0 : 1;
        QVERIFY2(gone * 4 <= before.size(),
                 qPrintable(QString("a zoom-out step recreated %1 of %2 tiles").arg(gone).arg(before.size())));
        // Image.retainWhileLoading is Qt 6.8+; older Qt (still supported) doesn't retain.
        // A slot left without a photo (the short last row of a day) goes blank by design.
        if (QLibraryInfo::version() >= QVersionNumber(6, 8)) {
            int blankedWithPhoto = 0;
            for (const auto &tile : before)
                blankedWithPhoto += tile && blanked.contains(tile.data()) && onScreen(tile)
                    && !tile->property("contentKey").toString().isEmpty() ? 1 : 0;
            QCOMPARE(blankedWithPhoto, 0);
        }
        QList<QPointer<QQuickItem>> afterOut;
        collectNamed(gridList, "tileThumbnail", afterOut);
        QSet<QQuickItem *> known;
        for (const auto &tile : afterOut)
            known.insert(tile.data());

        // Zoom back in: tiles are reused, and the spare slots stay for the way back out.
        pressChar(ui.window, '+');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), cols);
        QCOMPARE(model->tileSlots()->rowCount(), moreCols);
        QList<QPointer<QQuickItem>> afterIn;
        collectNamed(gridList, "tileThumbnail", afterIn);
        int created = 0;
        for (const auto &tile : afterIn)
            created += known.contains(tile.data()) ? 0 : 1;
        QVERIFY2(created * 4 <= afterIn.size(),
                 qPrintable(QString("a zoom-in step created %1 of %2 tiles").arg(created).arg(afterIn.size())));
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "first tile after zooming out and back");

        // Once the zoom has rested, the spare slots go.
        QTRY_COMPARE_WITH_TIMEOUT(model->tileSlots()->rowCount(), cols, 6000);
    }

    // #368: Qt Wayland delivers a touchpad pinch as the difference between successive
    // platform scales, and PinchHandler compounds those as ratios (closing to 0.4x reads as
    // 0.55x, opening to 2.5x as 4.3x). The handlers must report the real finger spread.
    void pinchHandlersFollowFingerSpread() {
        UiHarness ui;
        QVERIFY(ui.init("grid-pinch-finger-scale", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        QObject *pinch = gridArea->findChild<QObject *>("gridPinchHandler");
        if (!pinch)
            pinch = ui.window->findChild<QObject *>("gridPinchHandler");
        QVERIFY(pinch);
        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        const auto send = [&](Qt::NativeGestureType type, qreal value) {
            QNativeGestureEvent event(type, waylandSeatDevice(), 2, center, center, globalCenter, value, QPointF());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };

        // Fingers close to 0.4x of their starting spread in 30 even steps.
        send(Qt::BeginNativeGesture, 0);
        for (int i = 0; i < 30; ++i)
            send(Qt::ZoomNativeGesture, -0.02);
        QVERIFY2(qAbs(pinch->property("fingerScale").toReal() - 0.4) < 0.005,
                 qPrintable(QString("closing to 0.4x read as %1").arg(pinch->property("fingerScale").toReal())));
        send(Qt::EndNativeGesture, 0);
        QCOMPARE(pinch->property("fingerScale").toReal(), 1.0);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        // Fingers open to 2.5x in 30 even steps.
        send(Qt::BeginNativeGesture, 0);
        for (int i = 0; i < 30; ++i)
            send(Qt::ZoomNativeGesture, 0.05);
        QVERIFY2(qAbs(pinch->property("fingerScale").toReal() - 2.5) < 0.005,
                 qPrintable(QString("opening to 2.5x read as %1").arg(pinch->property("fingerScale").toReal())));
        send(Qt::EndNativeGesture, 0);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        // Out and back to exactly the starting spread ends on the starting columns.
        pressChar(ui.window, '3');
        pressChar(ui.window, '0');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        const int cols = gridArea->property("computedColumns").toInt();
        send(Qt::BeginNativeGesture, 0);
        for (int i = 0; i < 20; ++i)
            send(Qt::ZoomNativeGesture, 0.025);
        QVERIFY(gridArea->property("computedColumns").toInt() < cols);
        for (int i = 0; i < 20; ++i)
            send(Qt::ZoomNativeGesture, -0.025);
        send(Qt::EndNativeGesture, 0);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        QCOMPARE(gridArea->property("computedColumns").toInt(), cols);
    }

    void gridCtrlTouchpadZoomFollowsFingerTravel_data() {
        QTest::addColumn<qreal>("scrollFactor");
        QTest::newRow("no compositor scroll factor") << 0.0;
        QTest::newRow("Hyprland scroll factor 0.4") << 0.4;
    }

    // #369: the same finger travel zooms by the same amount whatever touchpad scroll
    // factor the compositor applied to the deltas before the app saw them.
    void gridCtrlTouchpadZoomFollowsFingerTravel() {
        QFETCH(qreal, scrollFactor);
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = scrollFactor;
        QVERIFY(ui.init("grid-ctrl-swipe-finger-travel", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        const auto drawnWidth = [&] {
            QQuickItem *tile = ui.visibleTile("icloud|2026-12-0");
            return tile ? tile->mapRectToScene(QRectF(0, 0, tile->width(), tile->height())).width() : 0.0;
        };
        const qreal before = drawnWidth();
        QVERIFY(before > 0);
        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        // 150 px of finger travel towards larger tiles, as 30 events. The compositor
        // delivers that travel multiplied by its scroll factor.
        const int fingerPx = 150;
        const int events = 30;
        const int delivered = qRound(fingerPx * (scrollFactor > 0 ? scrollFactor : 1.0) / events);
        QCOMPARE(qreal(delivered * events), fingerPx * (scrollFactor > 0 ? scrollFactor : 1.0));
        for (int i = 0; i < events; ++i) {
            QWheelEvent event(center, globalCenter, QPoint(0, delivered), QPoint(0, delivered * 12), Qt::NoButton,
                              Qt::ControlModifier, Qt::ScrollUpdate, false, Qt::MouseEventNotSynthesized,
                              waylandSeatDevice());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        }
        // Before the fingers lift: the drawn tiles have grown by e^(travel * gain).
        const qreal ratio = drawnWidth() / before;
        const qreal expected = std::exp(fingerPx * 0.002);
        QVERIFY2(qAbs(ratio - expected) < 0.04 * expected,
                 qPrintable(QString("150 px of finger travel drew tiles %1x, expected %2x").arg(ratio).arg(expected)));
        QWheelEvent end(center, globalCenter, QPoint(), QPoint(), Qt::NoButton, Qt::ControlModifier, Qt::ScrollEnd,
                        false, Qt::MouseEventNotSynthesized, waylandSeatDevice());
        end.setTimestamp(QTest::lastMouseTimestamp += 8);
        QCoreApplication::sendEvent(ui.window, &end);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
    }

    // #369: one Ctrl+two-finger swipe crosses at most one view, even when the fingers rest
    // (or a slow frame lands) between its events. A 120 ms pause used to end the gesture,
    // so the rest of the swipe crossed again, from Days through Months into Years.
    void gridCtrlTouchpadSwipeCrossesOneViewDespitePauses() {
        UiHarness ui;
        QVERIFY(ui.init("grid-ctrl-swipe-one-crossing", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        QCOMPARE(ui.backend->gridGranularity(), QString("days"));
        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        const auto sendCtrl = [&](Qt::ScrollPhase phase, int angle) {
            QWheelEvent event(center, globalCenter, QPoint(0, qRound(angle / 12.0)), QPoint(0, angle), Qt::NoButton,
                              Qt::ControlModifier, phase, false, Qt::MouseEventNotSynthesized, waylandSeatDevice());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };
        // 4000 px of zoom-out travel: far more than Days -> Months needs, resting 150 ms
        // between bursts while the fingers stay down (no ScrollEnd).
        for (int burst = 0; burst < 8; ++burst) {
            for (int i = 0; i < 50; ++i)
                sendCtrl(Qt::ScrollUpdate, -120);
            QTest::qWait(150);
        }
        sendCtrl(Qt::ScrollEnd, 0);
        QCOMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
    }

    void gridZoomGestureHandoffAndModeMemory() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        QVERIFY(ui.init("grid-zoom-handoff", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        auto sendGesture = [&](Qt::NativeGestureType type, qreal value) {
            QNativeGestureEvent event(type, waylandSeatDevice(), 2, center, center, globalCenter, value, QPointF());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };
        auto sendCtrl = [&](Qt::ScrollPhase phase, int angleY) {
            QWheelEvent event(center, globalCenter, QPoint(0, qRound(angleY / 12.0)), QPoint(0, angleY),
                              Qt::NoButton, Qt::ControlModifier, phase, false,
                              Qt::MouseEventNotSynthesized, waylandSeatDevice());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };
        const auto scale = [&] { return gridArea->property("visualScale").toReal(); };
        const auto cols = [&] { return gridArea->property("computedColumns").toInt(); };
        // Poll with plain waits: the settle advances on rendered frames.
        const auto waitIdle = [&] {
            for (int i = 0; i < 60 && gridArea->property("zoomBusy").toBool(); ++i)
                QTest::qWait(100);
            return !gridArea->property("zoomBusy").toBool();
        };

        // Ctrl+wheel over a date header keeps that header under the pointer instead of
        // centering the day's first photo there (which scrolled the header away).
        {
            auto *gridList = named(ui.root, "gridList");
            QVERIFY(gridList);
            const auto rowItem = [&](int row) {
                QQuickItem *item = nullptr;
                QMetaObject::invokeMethod(gridList, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, item), Q_ARG(int, row));
                return item;
            };
            int headerRow = 1; // the second day's header, below the top of the library
            while (headerRow < 8 && !(rowItem(headerRow) && rowItem(headerRow)->property("isHeader").toBool()))
                ++headerRow;
            QQuickItem *header = rowItem(headerRow);
            QVERIFY(header && header->property("isHeader").toBool());
            const int dayFirst = ui.backend->rowModel()->assetIndexAt(headerRow + 1, 0);
            QVERIFY(dayFirst > 0);
            const QPointF at = header->mapToScene(QPointF(header->width() * 0.3, header->height() * 0.5));
            QWheelEvent event(at, ui.window->mapToGlobal(at), QPoint(), QPoint(0, 120), Qt::NoButton,
                              Qt::ControlModifier, Qt::NoScrollPhase, false, Qt::MouseEventNotSynthesized,
                              waylandSeatDevice());
            event.setTimestamp(QTest::lastMouseTimestamp += 10);
            QCoreApplication::sendEvent(ui.window, &event);
            QVERIFY(waitIdle());
            QTRY_VERIFY(cols() < gridArea->property("autoColumns").toInt());
            // Zooming reflows rows: find the header again through its day's first photo.
            QQuickItem *after = rowItem(ui.backend->rowModel()->rowForAssetIndex(dayFirst) - 1);
            QVERIFY(after && after->property("isHeader").toBool());
            const qreal y = after->mapToScene(QPointF(0, after->height() * 0.5)).y();
            QVERIFY2(qAbs(y - at.y()) < 6, qPrintable(QString("header moved from y=%1 to %2").arg(at.y()).arg(y)));
            pressChar(ui.window, '0');
            QTRY_COMPARE(ui.backend->daysTileZoom(), 1.0);
            QVERIFY(waitIdle());
            QTest::qWait(350); // past the wheel accumulator's reset
        }

        // One pinch update that doubles the size crosses several column thresholds: all of
        // them are committed, so the release settles near half the columns, not one step in.
        {
            ui.backend->setDaysTileZoom(0.5);
            QVERIFY(waitIdle());
            QTRY_VERIFY(cols() >= 9);
            const int before = cols();
            QVERIFY(before >= 9);
            sendGesture(Qt::BeginNativeGesture, 0);
            sendGesture(Qt::ZoomNativeGesture, 1.0);
            sendGesture(Qt::EndNativeGesture, 0);
            QVERIFY(waitIdle());
            QVERIFY2(cols() <= before - 2, qPrintable(QString("a 2x pinch went %1 -> %2 columns").arg(before).arg(cols())));
            pressChar(ui.window, '0');
            QTRY_COMPARE(ui.backend->daysTileZoom(), 1.0);
            QVERIFY(waitIdle());
        }

        // A pinch that interrupts a running settle carries on from the drawn scale instead of
        // snapping to the unscaled layout on its first update. Start the settle synchronously
        // so QTest::keyClick's processEvents cannot advance the animation first (#540).
        {
            QWheelEvent stepIn(center, globalCenter, QPoint(), QPoint(0, 120),
                               Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false,
                               Qt::MouseEventNotSynthesized, waylandSeatDevice());
            stepIn.setTimestamp(QTest::lastMouseTimestamp += 10);
            QCoreApplication::sendEvent(ui.window, &stepIn);
        }
        QVERIFY(gridArea->property("zoomBusy").toBool());
        const qreal drawn = scale();
        QVERIFY2(qAbs(drawn - 1.0) > 0.05, "the step must start a visible settle");
        sendGesture(Qt::BeginNativeGesture, 0);
        sendGesture(Qt::ZoomNativeGesture, 0.01);
        QVERIFY2(qAbs(scale() - drawn * 1.01) < 0.02,
                 qPrintable(QString("pinch over a settle jumped from %1 to %2").arg(drawn).arg(scale())));
        sendGesture(Qt::EndNativeGesture, 0);
        QVERIFY(waitIdle());
        QTRY_VERIFY(qAbs(scale() - 1.0) < 0.01);
        pressChar(ui.window, '0');
        QTRY_COMPARE(ui.backend->daysTileZoom(), 1.0);
        QVERIFY(waitIdle());

        // Phased Ctrl+touchpad scrolling (ScrollUpdate without ScrollBegin, then ScrollEnd)
        // zooms continuously and monotonically, and the zoom settles afterwards.
        const int autoCols = cols();
        int prev = autoCols;
        for (int i = 0; i < 14; ++i) {
            sendCtrl(Qt::ScrollUpdate, 120);
            QVERIFY2(cols() <= prev, qPrintable(QString("Ctrl+touchpad step %1: %2 -> %3").arg(i).arg(prev).arg(cols())));
            prev = cols();
        }
        sendCtrl(Qt::ScrollEnd, 0);
        QVERIFY(cols() < autoCols);
        QVERIFY(waitIdle());
        QTRY_VERIFY(qAbs(scale() - 1.0) < 0.01);
        // The photo under the zoom point is still drawn there, with its fixture pixels.
        const QImage frame = grabScene(ui.window);
        int green = 0; // a 9x9 patch, so a tile gap under the point can't fail it
        for (int dy = -4; dy <= 4; ++dy)
            for (int dx = -4; dx <= 4; ++dx)
                green += isGreenPixel(frame.pixelColor((center * frame.devicePixelRatio()).toPoint() + QPoint(dx, dy))) ? 1 : 0;
        QVERIFY2(green > 40, qPrintable(QString("%1 green pixels under the zoom point").arg(green)));

        // Zooming in from Months returns to the grid mode it came from (All Photos here), by
        // Ctrl+wheel over the month cards and by Reset, which resets that mode only.
        const double daysZoom = ui.backend->daysTileZoom();
        QVERIFY(daysZoom > 1.0);
        pressChar(ui.window, '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        // Straight to the densest tiles (the column floor), then one '-' crosses into Months:
        // stepping there key by key only repeats what the step tests already cover.
        auto zoomOutToMonths = [&] {
            ui.backend->setAllTileZoom(0.15);
            QVERIFY(waitIdle());
            for (int i = 0; i < 4 && ui.backend->gridGranularity() == QString("all"); ++i) {
                pressChar(ui.window, '-');
                QVERIFY(waitIdle());
            }
            QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
            QVERIFY(waitIdle());
        };
        zoomOutToMonths();
        QVERIFY(ui.backend->allTileZoom() < 1.0);
        // The pinch-in detent names where it goes: All Photos, where zoom came from.
        sendGesture(Qt::BeginNativeGesture, 0);
        sendGesture(Qt::ZoomNativeGesture, 0.1);
        QTRY_COMPARE(named(ui.root, "gridZoomHudLabel")->property("text").toString(),
                     QCoreApplication::translate("Main", "→ All Photos"));
        sendGesture(Qt::EndNativeGesture, 0);
        QCOMPARE(ui.backend->gridGranularity(), QString("months"));
        QVERIFY(waitIdle());
        QTest::qWait(350); // past the wheel accumulator's reset
        QTRY_VERIFY(named(ui.root, "monthsList") && named(ui.root, "monthsList")->isVisible());
        sendCtrl(Qt::NoScrollPhase, 120);
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        QVERIFY(waitIdle());
        zoomOutToMonths();
        pressChar(ui.window, '0');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        QCOMPARE(ui.backend->allTileZoom(), 1.0);
        QCOMPARE(ui.backend->daysTileZoom(), daysZoom);

        // Keyboard zoom in from Years opens the active year, not whichever card is mid-screen.
        zoomOutToMonths();
        pressChar(ui.window, '-');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        QVERIFY(waitIdle());
        const int activeYear = gridArea->property("activeYear").toInt();
        QVERIFY(activeYear >= 2018);
        pressChar(ui.window, '+');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_COMPARE(gridArea->property("activeYear").toInt(), activeYear);
        QVERIFY(waitIdle());

        // A requested month beside others in its row stays the one keyboard zoom opens.
        // February is never first in its row at 2-4 columns (months run Dec..Jan).
        QObject *compItem = named(ui.root, "compressedViewsLoader")->property("item").value<QObject *>();
        QVERIFY(compItem && compItem->property("monthColumns").toInt() > 1);
        QMetaObject::invokeMethod(compItem, "scrollToYearMonth", Q_ARG(QVariant, 2019), Q_ARG(QVariant, 2));
        QVERIFY(compItem->property("monthColumns").toInt() <= 4);
        QTRY_COMPARE(gridArea->property("activeMonth").toInt(), 2);
        QCOMPARE(gridArea->property("activeYear").toInt(), 2019);
        QTest::qWait(200); // let the list settle and re-sync: the pin must survive it
        QCOMPARE(gridArea->property("activeMonth").toInt(), 2);
        pressChar(ui.window, '+');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        QVERIFY(waitIdle());
        QTRY_VERIFY(ui.visibleTile("icloud|2019-02-0") != nullptr);

        // A two-notch Ctrl+wheel event crosses one view at a time: Years -> Months, not on
        // into the grid before Months has positioned itself.
        zoomOutToMonths();
        pressChar(ui.window, '-');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        QVERIFY(waitIdle());
        QTest::qWait(350); // past the wheel accumulator's reset
        sendCtrl(Qt::NoScrollPhase, 240);
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QVERIFY(waitIdle());
        QCOMPARE(ui.backend->gridGranularity(), QString("months"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #357: a zoom that crosses into Months or Years puts the date's card where the photo was, and zooming back
    // into that month returns to the photo, at its height, not to the month's first row. Zooming
    // into another month shows its start under the pointer.
    void zoomCrossingsKeepThePlace_data() {
        QTest::addColumn<QString>("mode");
        QTest::addColumn<bool>("pinch");
        QTest::addColumn<bool>("viaYears");
        QTest::newRow("days-wheel") << QString("days") << false << false;
        QTest::newRow("days-wheel-years") << QString("days") << false << true;
        QTest::newRow("all-pinch") << QString("all") << true << false;
        QTest::newRow("all-pinch-years") << QString("all") << true << true;
    }
    void zoomCrossingsKeepThePlace() {
        QFETCH(QString, mode);
        QFETCH(bool, pinch);
        QFETCH(bool, viaYears);
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QVERIFY(ui.init(QStringLiteral("zoom-crossing-") + QTest::currentDataTag(), "en", false, seedBigMonthCatalog));
        ui.backend->setGridGranularity(mode);
        mode == "all" ? ui.backend->setAllTileZoom(0.15) : ui.backend->setDaysTileZoom(0.15); // the densest
        auto *area = named(ui.root, "gridArea");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(area && grid);
        const auto waitIdle = [&] {
            QTRY_VERIFY(!area->property("zoomBusy").toBool());
            settle(ui.window);
        };
        waitIdle();

        // The blue photo, well into March 2019's 600, in the middle of the view.
        const QString key = "icloud|big-400";
        const chitra::PhotoRowModel *model = ui.backend->rowModel();
        QTRY_VERIFY(model->indexForKey(key) > 0);
        QVERIFY(QMetaObject::invokeMethod(grid, "positionViewAtIndex", Q_ARG(int, model->rowForAssetIndex(model->indexForKey(key))),
                                          Q_ARG(int, 1))); // ListView.Center
        settle(ui.window);
        ui.verifyTileRenderedColor(key, isBluePixel, "the photo, blue");
        const auto tileCenter = [&] {
            auto *tile = ui.visibleTile(key);
            return tile ? tile->mapToScene(QPointF(tile->width() / 2, tile->height() / 2)) : QPointF(-1e6, -1e6);
        };
        const QPointF at = tileCenter();
        const auto zoomAt = [&](const QPointF &pos, int dir) {
            const QString before = ui.backend->gridGranularity();
            for (int i = 0; i < 8 && ui.backend->gridGranularity() == before; ++i) {
                if (pinch)
                    touchpadPinch(ui.window, pos, QList<qreal>(dir > 0 ? 6 : 7, dir * 0.04)); // no further than the crossing
                else
                    ctrlWheel(ui.window, pos, dir);
            }
            QVERIFY(ui.backend->gridGranularity() != before);
            waitIdle();
        };
        const auto cardSpans = [&](const QString &name, qreal sceneY) {
            auto *card = named(ui.root, name);
            const QRectF rect = card ? card->mapRectToScene(card->boundingRect()) : QRectF();
            return sceneY >= rect.top() && sceneY <= rect.bottom();
        };

        // Out and straight back.
        zoomAt(at, -1);
        QCOMPARE(ui.backend->gridGranularity(), QString("months"));
        QVERIFY(cardSpans("monthCard_2019_3", at.y()));
        QCOMPARE(area->property("activeMonth").toInt(), 3);
        if (viaYears) {
            zoomAt(at, -1);
            QCOMPARE(ui.backend->gridGranularity(), QString("years"));
            QVERIFY(cardSpans("yearCard_2019", at.y()));
            zoomAt(at, 1);
            QCOMPARE(ui.backend->gridGranularity(), QString("months"));
            QVERIFY(cardSpans("monthCard_2019_3", at.y()));
        }
        zoomAt(at, 1);
        QCOMPARE(ui.backend->gridGranularity(), mode);
        QVERIFY2(QLineF(tileCenter(), at).length() < 2,
                 qPrintable(QString("the photo went from y=%1 to y=%2").arg(at.y()).arg(tileCenter().y())));
        ui.verifyTileRenderedColor(key, isBluePixel, "the photo, blue, again");

        // Out, the cards scrolled, and in on the month's card where it is now.
        zoomAt(at, -1);
        auto *cards = named(ui.root, "monthsList");
        QVERIFY(cards);
        const qreal cardsY = cards->property("contentY").toReal();
        auto *wheel = cards->property("wheel").value<QObject *>();
        QVERIFY(wheel);
        waylandWheel(ui.window, cards, 1);
        QTRY_VERIFY(!wheel->property("easing").toBool() && qAbs(cards->property("contentY").toReal() - cardsY) > 20);
        auto *march = named(ui.root, "monthCard_2019_3");
        QVERIFY(march && inViewport(march, cards));
        zoomAt(march->mapToScene(QPointF(march->width() / 2, march->height() / 2)), 1);
        QVERIFY2(QLineF(tileCenter(), at).length() < 2, "the photo is not back after the cards scrolled");

        // Out, and into the month beside or above it: its first photos, at the pointer.
        zoomAt(at, -1);
        auto *april = named(ui.root, "monthCard_2019_4");
        QVERIFY(april && inViewport(april, named(ui.root, "monthsList"))); // new cards: the last ones went
        const QPointF there = april->mapToScene(QPointF(april->width() / 2, april->height() / 2));
        QVERIFY(QLineF(there, at).length() > 20);
        zoomAt(there, 1);
        QCOMPARE(ui.backend->gridGranularity(), mode);
        auto *first = ui.visibleTile("icloud|2019-04-0");
        QVERIFY(first);
        QVERIFY(qAbs(first->mapToScene(QPointF(0, first->height() / 2)).y() - there.y()) <= first->height() + 42);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-04-0"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A year's card stands for its December. One without photos then opens at its heading, also at the pointer.
    void zoomIntoAYearWithoutDecemberKeepsItsHeight() {
        UiHarness ui;
        QVERIFY(ui.init("zoom-no-december", "en", false, seedBigMonthCatalog));
        pressChar(ui.window, '1');
        QTRY_VERIFY(named(ui.root, "timelineYear_2021"));
        click(ui.window, named(ui.root, "timelineYear_2021"));
        QTRY_VERIFY(named(ui.root, "yearCard_2021") && inViewport(named(ui.root, "yearCard_2021"), named(ui.root, "yearsList")));
        settle(ui.window);
        auto *card = named(ui.root, "yearCard_2021");
        const QPointF at = card->mapToScene(QPointF(card->width() / 2, card->height() - 10));
        ctrlWheel(ui.window, at, 1);
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_VERIFY(!named(ui.root, "gridArea")->property("zoomBusy").toBool());
        auto *november = named(ui.root, "monthCard_2021_11");
        QVERIFY(november);
        const qreal below = november->mapToScene(QPointF()).y() - at.y(); // the heading is between them
        QVERIFY2(below > 0 && below < 80, qPrintable(QString("November is %1 px below the pointer").arg(below)));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // By keyboard at the top of the grid: the focused photo further down is still what stays.
    void keyboardZoomAtTheTopKeepsTheFocusedPhoto() {
        UiHarness ui;
        QVERIFY(ui.init("zoom-keys-top", "en", false, seedBigMonthCatalog));
        ui.backend->setDaysTileZoom(0.15);
        auto *area = named(ui.root, "gridArea");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(area && grid);
        QTRY_VERIFY(!area->property("zoomBusy").toBool());
        const QString key = "icloud|2026-07-0";
        QTRY_VERIFY(ui.visibleTile(key));
        ui.backend->setFocusedIndex(ui.backend->rowModel()->indexForKey(key));
        settle(ui.window);
        QVERIFY(grid->property("atYBeginning").toBool());
        const qreal y = ui.visibleTile(key)->mapToScene(QPointF()).y();
        pressChar(ui.window, '-');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_VERIFY(!area->property("zoomBusy").toBool());
        QCOMPARE(area->property("activeMonth").toInt(), 7);
        auto *card = named(ui.root, "monthCard_2026_7");
        QVERIFY(card);
        const QRectF rect = card->mapRectToScene(card->boundingRect());
        QVERIFY2((y >= rect.top() && y <= rect.bottom()) || named(ui.root, "monthsList")->property("atYBeginning").toBool(),
                 qPrintable(QString("photo at %1, its card at %2").arg(y).arg(rect.top())));
        pressChar(ui.window, '+');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QTRY_VERIFY(!area->property("zoomBusy").toBool());
        QTRY_VERIFY(ui.visibleTile(key));
        QVERIFY(qAbs(ui.visibleTile(key)->mapToScene(QPointF()).y() - y) < 2);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The same by keyboard, which has no pointer: the focused photo is what stays (#357).
    void keyboardZoomReturnsToTheFocusedPhoto() {
        UiHarness ui;
        QVERIFY(ui.init("zoom-crossing-keys", "en", false, seedBigMonthCatalog));
        ui.backend->setDaysTileZoom(0.15);
        auto *area = named(ui.root, "gridArea");
        QVERIFY(area);
        QTRY_VERIFY(!area->property("zoomBusy").toBool());
        const QString key = "icloud|big-400";
        const int index = ui.backend->rowModel()->indexForKey(key);
        QVERIFY(index > 0);
        ui.backend->setFocusedIndex(index - 1);
        pressKey(ui.window, Qt::Key_Right); // brings it into view
        QTRY_VERIFY(ui.visibleTile(key));
        settle(ui.window);
        const qreal y = ui.visibleTile(key)->mapToScene(QPointF()).y();
        for (const char *view : {"months", "years"}) {
            pressChar(ui.window, '-');
            QTRY_COMPARE(ui.backend->gridGranularity(), QString(view));
            QTRY_VERIFY(!area->property("zoomBusy").toBool());
        }
        for (const char *view : {"months", "days"}) {
            pressChar(ui.window, '+');
            QTRY_COMPARE(ui.backend->gridGranularity(), QString(view));
            QTRY_VERIFY(!area->property("zoomBusy").toBool());
        }
        QTRY_VERIFY(ui.visibleTile(key));
        QVERIFY(qAbs(ui.visibleTile(key)->mapToScene(QPointF()).y() - y) < 2);
        QCOMPARE(ui.backend->focusedIndex(), index);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // RTL: Row lays out only a row's own tiles, right to left, so a tail row narrower than
    // the grid must hit-test by its own tile count, not the grid's column count.
    void gridZoomAnchorsRtlPartialRow() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        QVERIFY(ui.init("grid-zoom-rtl-anchor", "ar", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-11-1") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        // Each fixture month is one day of six photos: at more than six columns, every row
        // is a partial one.
        for (int i = 0; i < 12 && gridArea->property("computedColumns").toInt() <= 6; ++i) {
            pressChar(ui.window, '-');
            QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        }
        QVERIFY(gridArea->property("computedColumns").toInt() > 6);
        for (const char *key : {"icloud|2026-11-1", "icloud|2026-11-4"}) {
            QTRY_VERIFY(ui.visibleTile(key) != nullptr);
            auto *tile = ui.visibleTile(key);
            const QPointF at = gridArea->mapFromItem(tile, QPointF(tile->width() / 2, tile->height() / 2));
            QVariant anchor;
            QVERIFY(QMetaObject::invokeMethod(gridArea, "focalAnchor", Q_RETURN_ARG(QVariant, anchor),
                                              Q_ARG(QVariant, at.x()), Q_ARG(QVariant, at.y())));
            QCOMPARE(anchor.toMap().value("asset").toInt(), tile->property("flatIdx").toInt());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #575: a row with fewer photos than columns starts at the edge a full row starts at: the
    // right one in a right-to-left language, where it used to sit at the left.
    void shortRowsStartWhereFullRowsDo_data() {
        QTest::addColumn<QString>("language");
        QTest::newRow("en") << QString("en");
        QTest::newRow("ar-rtl") << QString("ar");
    }

    void shortRowsStartWhereFullRowsDo() {
        QFETCH(QString, language);
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("short-rows-" + language, language, false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(gridArea && grid);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        // Each fixture month is one day of six photos: at fewer than six columns the day is a
        // full row and then a short one.
        for (int i = 0; i < 12 && gridArea->property("computedColumns").toInt() >= 6; ++i) {
            pressChar(ui.window, '+');
            QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        }
        const int columns = gridArea->property("computedColumns").toInt();
        QVERIFY2(columns >= 2 && columns < 6, qPrintable(QString::number(columns)));
        settle(ui.window);

        const QString fullKey = "icloud|2026-12-0";
        const QString shortKey = QStringLiteral("icloud|2026-12-%1").arg(columns);
        QTRY_VERIFY(ui.visibleTile(fullKey) && ui.visibleTile(shortKey));
        auto *full = ui.visibleTile(fullKey);
        auto *tail = ui.visibleTile(shortKey);
        const QRectF fullRect = full->mapRectToItem(grid, full->boundingRect());
        const QRectF tailRect = tail->mapRectToItem(grid, tail->boundingRect());
        QVERIFY(tailRect.top() > fullRect.bottom()); // the row below
        const bool rtl = language == "ar";
        QCOMPARE(QGuiApplication::layoutDirection(), rtl ? Qt::RightToLeft : Qt::LeftToRight);
        const qreal fullEdge = rtl ? fullRect.right() : fullRect.left();
        const qreal tailEdge = rtl ? tailRect.right() : tailRect.left();
        QVERIFY2(qAbs(fullEdge - tailEdge) < 0.5,
                 qPrintable(QStringLiteral("the full row starts at %1, the short one at %2").arg(fullEdge).arg(tailEdge)));
        // And that edge is the grid's own, within the gap a row may leave.
        const qreal gridEdge = rtl ? grid->width() : 0;
        QVERIFY2(qAbs(tailEdge - gridEdge) < full->width() / 2,
                 qPrintable(QStringLiteral("the row starts %1 px from the grid's edge").arg(qAbs(tailEdge - gridEdge))));

        // The pointer finds that photo where it is drawn: a click, and the zoom's anchor.
        click(ui.window, tail);
        QTRY_COMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), shortKey);
        const QPointF at = gridArea->mapFromItem(tail, QPointF(tail->width() / 2, tail->height() / 2));
        QVariant anchor;
        QVERIFY(QMetaObject::invokeMethod(gridArea, "focalAnchor", Q_RETURN_ARG(QVariant, anchor),
                                          Q_ARG(QVariant, at.x()), Q_ARG(QVariant, at.y())));
        QCOMPARE(anchor.toMap().value("asset").toInt(), tail->property("flatIdx").toInt());
        QVERIFY(ui.snapshot("short-row"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #361/#367: a column change hands live tiles other photos. A tile whose new photo is
    // still loading keeps the pixels it had, also across a second step taken before the
    // first replacement arrived, and then shows the replacement.
    void gridZoomHoldsPixelsWhileReassignedTileLoads() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        if (QLibraryInfo::version() < QVersionNumber(6, 8))
            QSKIP("Image.retainWhileLoading needs Qt 6.8");
        UiHarness ui;
        const QString green = ui.dir.filePath("green.png");
        const QString blue = ui.dir.filePath("blue.png");
        const QString release = ui.dir.filePath("release");
        QVERIFY(saveSolidPng(green, QColor("#208050")));
        QVERIFY(saveSolidPng(blue, QColor("#2050d0")));
        const QString mock = heldThumbSidecar(ui.dir.path(), "blue.png");
        QVERIFY(!mock.isEmpty());

        // One day of photos, newest first. Every third has a cached green thumbnail; the
        // rest must be fetched, and the mock sidecar holds those fetches. Whatever the
        // column count, a zoom-in step moves a cached photo's tile on to an uncached one.
        const int count = 60;
        QStringList ids;
        for (int i = 0; i < count; ++i)
            ids << QStringLiteral("re-%1").arg(i);
        const auto seed = [&](const QString &data, const QString &root) {
            if (!seedThumbPhotos(data, ids))
                return false;
            for (int i = 0; i < count; i += 3) {
                if (cacheThumb(data, root, ids.at(i), green).isEmpty())
                    return false;
            }
            return true;
        };
        QVERIFY(ui.init("grid-zoom-reassign-hold", "en", false, seed, mock, true));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        const auto key = [](int i) { return QStringLiteral("icloud|re-%1").arg(i); };
        const int cols = gridArea->property("computedColumns").toInt();
        QVERIFY(cols >= 5 && 2 * cols < count);
        // A cached photo in the second row, far enough left to stay in that row.
        int first = cols;
        while (first % 3 != 0)
            ++first;
        ui.verifyTileRenderedColor(key(first), isGreenPixel, "the tile starts green");
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        // Its tile, sampled from a frame grabbed straight after each key press.
        QPointer<QQuickItem> tile = ui.visibleTile(key(first));
        QVERIFY(tile);
        const auto heldGreen = [&](int photo, const char *what) {
            if (ui.visibleTile(key(photo)) != tile.data())
                return QStringLiteral("%1: the tile was not handed photo %2").arg(what).arg(photo);
            auto *thumb = named(tile, "tileThumbnail");
            if (!thumb || thumb->property("status").toInt() != 2)
                return QStringLiteral("%1: the replacement is not loading (status %2, key %3, rendered %4, source %5)").arg(what)
                    .arg(thumb ? thumb->property("status").toInt() : -1).arg(thumb ? thumb->property("contentKey").toString() : QString(),
                         thumb ? thumb->property("renderedKey").toString() : QString(), thumb ? thumb->property("source").toString() : QString());
            const QImage frame = grabScene(ui.window);
            const QPointF center = tile->mapToScene(QPointF(tile->width() / 2, tile->height() / 2));
            const QColor c = frame.pixelColor((center * frame.devicePixelRatio()).toPoint());
            return isGreenPixel(c) ? QString() : QStringLiteral("%1: tile drew %2").arg(what, c.name());
        };
        pressChar(ui.window, '+');
        QCOMPARE(gridArea->property("computedColumns").toInt(), cols - 1);
        QString problem = heldGreen(first - 1, "first step");
        QVERIFY2(problem.isEmpty(), qPrintable(problem));
        // A second step before the first replacement arrived (rapid Ctrl+wheel, a pinch), and within the
        // 180 ms for which a tile keeps its old pixels.
        {
            const AtSpeed rapid;
            pressChar(ui.window, '+');
        }
        QCOMPARE(gridArea->property("computedColumns").toInt(), cols - 2);
        problem = heldGreen(first - 2, "second step");
        QVERIFY2(problem.isEmpty(), qPrintable(problem));

        // Released, the tile shows its new photo.
        QVERIFY(writeFile(release, "go"));
        ui.verifyTileRenderedColor(key(first - 2), isBluePixel, "replacement renders blue");
    }

    void gridZoomRetainsTextureWhileReplacementDecodePending() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        // Image.retainWhileLoading is Qt 6.8+; older Qt (still supported) simply doesn't retain.
        if (QLibraryInfo::version() < QVersionNumber(6, 8))
            QSKIP("Image.retainWhileLoading needs Qt 6.8");
        UiHarness ui;
        const QString green = ui.dir.filePath("green.png");
        const QString blue = ui.dir.filePath("blue.png");
        const QString release = ui.dir.filePath("release");
        QVERIFY(saveSolidPng(green, QColor("#208050")));
        QVERIFY(saveSolidPng(blue, QColor("#2050d0")));
        const QString mock = heldThumbSidecar(ui.dir.path(), "blue.png");
        QVERIFY(!mock.isEmpty());

        QString cachedThumbPath;
        const auto seed = [&](const QString &data, const QString &root) {
            if (!seedThumbPhotos(data, {"hold-0"}))
                return false;
            cachedThumbPath = cacheThumb(data, root, "hold-0", green);
            return !cachedThumbPath.isEmpty();
        };

        QVERIFY(ui.init("grid-zoom-retain-texture", "en", false, seed, mock, true));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        ui.verifyTileRenderedColor("icloud|hold-0", isGreenPixel, "initial tile renders green");
        auto *tile = ui.visibleTile("icloud|hold-0");
        QVERIFY(tile);
        auto *sharp = named(tile, "tileThumbnail");
        QVERIFY(sharp);
        QVERIFY(sharp->property("hasRetainWhileLoading").toBool());

        // Remove the cached disk file so the next settled decode bucket must fetch from the
        // mocked sidecar and stays held in Image.Loading until `release` is written.
        const int initialBucket = gridArea->property("settledDecodePixels").toInt();
        QVERIFY(QFile::remove(cachedThumbPath));

        // Zoom in until targetDecodePixels crosses into a larger bucket.
        for (int i = 0; i < 4 && gridArea->property("targetDecodePixels").toInt() == initialBucket; ++i)
            pressChar(ui.window, '+');
        QVERIFY(gridArea->property("targetDecodePixels").toInt() > initialBucket);
        // Decode bucket stays frozen while zoom settle animation is busy, then upgrades.
        QTRY_VERIFY(gridArea->property("settledDecodePixels").toInt() > initialBucket);
        auto currentSharp = [&]() -> QQuickItem * {
            QQuickItem *t = ui.visibleTile("icloud|hold-0");
            return t ? named(t, "tileThumbnail") : nullptr;
        };
        QTRY_VERIFY(currentSharp() != nullptr && currentSharp()->property("status").toInt() == 2); // Image.Loading (held by sidecar)
        QVERIFY(qFuzzyCompare(currentSharp()->opacity(), 1.0));

        // Directly grab intermediate rendered frames while replacement decode is still pending:
        // retained green pixels must remain on screen with zero blank flash.
        for (int f = 0; f < 3; ++f) {
            ui.window->update();
            const QImage frame = grabScene(ui.window);
            QVERIFY(!frame.isNull());
            QPointer<QQuickItem> curTile = ui.visibleTile("icloud|hold-0");
            QPointer<QQuickItem> curSharp = curTile ? named(curTile, "tileThumbnail") : nullptr;
            QVERIFY(curTile && curSharp);
            const QPointF center = curTile->mapToScene(QPointF(curTile->width() / 2, curTile->height() / 2));
            const QPoint px = (center * frame.devicePixelRatio()).toPoint();
            QVERIFY(frame.rect().contains(px));
            const QColor c = frame.pixelColor(px);
            QVERIFY2(isGreenPixel(c), qPrintable(QString("Blank flash on frame %1: %2 (status=%3)")
                .arg(f).arg(c.name()).arg(curSharp->property("status").toInt())));
            QCOMPARE(curSharp->property("status").toInt(), 2);
        }

        // Release the held replacement decode and verify clean transition to the new blue pixels.
        QVERIFY(writeFile(release, "go"));
        ui.verifyTileRenderedColor("icloud|hold-0", isBluePixel, "replacement decode finishes cleanly");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q39 (#358): active zoom gestures decode at quantized buckets; once settled, tiles refine
    // to exact on-screen physical pixels (capped at 512 px) without a blank flash.
    void gridZoomUsesQuantizedBucketThenExactSettledSize() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        const QString green = ui.dir.filePath("green.png");
        const QString blue = ui.dir.filePath("blue.png");
        const QString release = ui.dir.filePath("release");
        QVERIFY(saveSolidPng(green, QColor("#208050"), 640, 480));
        QVERIFY(saveSolidPng(blue, QColor("#2050d0"), 640, 480));
        const QString mock = heldThumbSidecar(ui.dir.path(), "blue.png");
        QVERIFY(!mock.isEmpty());

        QString cachedThumbPath;
        const auto seed = [&](const QString &data, const QString &root) {
            if (!seedThumbPhotos(data, {"exact-0"}, {640, 480}))
                return false;
            cachedThumbPath = cacheThumb(data, root, "exact-0", green);
            return !cachedThumbPath.isEmpty();
        };

        QVERIFY(ui.init("grid-zoom-exact-settled", "en", false, seed, mock, true));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        ui.verifyTileRenderedColor("icloud|exact-0", isGreenPixel, "initial tile renders green");
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        const qreal dpr = ui.window->devicePixelRatio();
        const auto expectedExact = [&] {
            const double tilePx = gridArea->property("tileSize").toDouble();
            return chitra::grid::settledDecodePixelsForPixels(int(std::ceil(tilePx * dpr)));
        };
        const auto currentSharp = [&]() -> QQuickItem * {
            QQuickItem *t = ui.visibleTile("icloud|exact-0");
            return t ? named(t, "tileThumbnail") : nullptr;
        };

        const auto verifyDecodeSize = [&](int expectedPx) {
            QQuickItem *sharp = currentSharp();
            QVERIFY(sharp != nullptr);
            const QUrl url = sharp->property("source").toUrl();
            QCOMPARE(QUrlQuery(url).queryItemValue(QStringLiteral("px")).toInt(), expectedPx);
        };

        // 1. At rest (startup): exact physical on-screen pixel size, not the larger quantized bucket.
        const int restExact = expectedExact();
        const int restBucket = gridArea->property("bucketDecodePixels").toInt();
        QVERIFY2(restExact != restBucket,
                 qPrintable(QString("expected non-bucket tile size at rest: exact=%1 bucket=%2").arg(restExact).arg(restBucket)));
        QCOMPARE(gridArea->property("targetDecodePixels").toInt(), restExact);
        QCOMPARE(gridArea->property("settledDecodePixels").toInt(), restExact);
        verifyDecodeSize(restExact);
        // Decoded image covers the exact square tile (min side equals requested px for 640x480).
        QTRY_COMPARE(qMin(qRound(currentSharp()->implicitWidth()), qRound(currentSharp()->implicitHeight())), restExact);

        // 2. Active continuous pinch gesture: uses quantized bucket while zoomBusy is true.
        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        auto sendGesture = [&](Qt::NativeGestureType type, qreal value) {
            QNativeGestureEvent event(type, waylandSeatDevice(), 2, center, center, globalCenter, value, QPointF());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };
        const int colsBefore = gridArea->property("computedColumns").toInt();
        sendGesture(Qt::BeginNativeGesture, 0);
        // Pinch in across one column threshold so tileSize changes while the gesture stays active.
        sendGesture(Qt::ZoomNativeGesture, 0.35);
        QVERIFY(gridArea->property("zoomBusy").toBool());
        QVERIFY(gridArea->property("computedColumns").toInt() < colsBefore);
        const int gestureExact = expectedExact();
        const int gestureBucket = gridArea->property("bucketDecodePixels").toInt();
        QVERIFY2(gestureExact != gestureBucket,
                 qPrintable(QString("expected non-bucket tile size during pinch: exact=%1 bucket=%2")
                                .arg(gestureExact).arg(gestureBucket)));
        QCOMPARE(gridArea->property("targetDecodePixels").toInt(), gestureExact);
        QCOMPARE(gridArea->property("settledDecodePixels").toInt(), gestureBucket);
        verifyDecodeSize(gestureBucket);
        // Let the quantized decode finish from the local green file before holding the settle refine.
        QTRY_COMPARE(currentSharp()->property("status").toInt(), 1); // Image.Ready
        QCOMPARE(qMin(qRound(currentSharp()->implicitWidth()), qRound(currentSharp()->implicitHeight())), gestureBucket);

        // 3. End pinch: once settled, decode switches from quantized bucket to exact size with no blank flash.
        QVERIFY(QFile::remove(cachedThumbPath));
        sendGesture(Qt::EndNativeGesture, 0);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        QTRY_COMPARE(gridArea->property("settledDecodePixels").toInt(), gestureExact);
        verifyDecodeSize(gestureExact);
        QTRY_COMPARE(currentSharp()->property("status").toInt(), 2); // Image.Loading (held by mock sidecar)
        // Image.retainWhileLoading is Qt 6.8+; older Qt drops opacity until replacement arrives.
        if (QLibraryInfo::version() >= QVersionNumber(6, 8)) {
            QVERIFY(currentSharp()->property("hasRetainWhileLoading").toBool());
            QVERIFY(qFuzzyCompare(currentSharp()->opacity(), 1.0));
            for (int f = 0; f < 3; ++f) {
                ui.window->update();
                const QImage frame = grabScene(ui.window);
                QVERIFY(!frame.isNull());
                QPointer<QQuickItem> curTile = ui.visibleTile("icloud|exact-0");
                QVERIFY(curTile);
                const QPointF tileCenter = curTile->mapToScene(QPointF(curTile->width() / 2, curTile->height() / 2));
                const QPoint px = (tileCenter * frame.devicePixelRatio()).toPoint();
                QVERIFY(frame.rect().contains(px));
                const QColor c = frame.pixelColor(px);
                QVERIFY2(isGreenPixel(c), qPrintable(QString("Blank flash on settle frame %1: %2").arg(f).arg(c.name())));
            }
        }
        QVERIFY(writeFile(release, "go"));
        ui.verifyTileRenderedColor("icloud|exact-0", isBluePixel, "exact settled decode finishes cleanly");

        // Resting cache budget matches the exact settled size (not the larger quantized bucket).
        const int liveTiles = gridArea->property("liveTiles").toInt();
        const qint64 expectedBudget = qBound(
            chitra::ThumbImageProvider::kMinThumbBudgetBytes,
            qint64(gestureExact) * gestureExact * 4 * liveTiles * 3 * 4 / 3,
            chitra::ThumbImageProvider::kMaxThumbBudgetBytes);
        QTRY_COMPARE(ui.backend->decodedThumbnailBudget(), expectedBudget);

        // 4. Cap at 512 px when tiles grow larger than 512 physical px.
        ui.window->resize(1400, 740);
        QTRY_VERIFY(gridArea->property("usableWidth").toInt() >= 1100);
        for (int i = 0; i < 6 && gridArea->property("computedColumns").toInt() > 2; ++i)
            pressChar(ui.window, '+');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), 2);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        QVERIFY(gridArea->property("tileSize").toDouble() * dpr > chitra::grid::kMaxDecodePixels);
        QCOMPARE(gridArea->property("targetDecodePixels").toInt(), chitra::grid::kMaxDecodePixels);
        QTRY_COMPARE(gridArea->property("settledDecodePixels").toInt(), chitra::grid::kMaxDecodePixels);
        verifyDecodeSize(chitra::grid::kMaxDecodePixels);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The keys of the selected photos in the view.
    static QStringList selectedKeys(const std::unique_ptr<chitra::Backend> &backend) {
        QStringList keys;
        for (int i = 0; i < backend->rowModel()->loadedCount(); ++i)
            if (backend->isSelected(i))
                keys << backend->rowModel()->compositeKeyAt(i);
        keys.sort();
        return keys;
    }

    // #671: a selection that Ctrl+click starts also takes the current photo, if the user picked it.
    void ctrlClickTakesThePickedPhoto() {
        UiHarness ui;
        QVERIFY(ui.init("ctrl-click-current", "en", false, seedMultiYearCatalog));
        const QString newest = "icloud|2026-12-0", a = "icloud|2026-12-2", b = "icloud|2026-12-3";
        QTRY_VERIFY(ui.visibleTile(newest) && ui.visibleTile(a) && ui.visibleTile(b));
        settle(ui.window);
        const auto ctrlClick = [&](const QString &key) { click(ui.window, ui.visibleTile(key), Qt::ControlModifier); };
        const auto focused = [&] { return ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()); };

        // At launch the ring is where the app put it.
        QVERIFY(focused() != b);
        ctrlClick(b);
        QCOMPARE(selectedKeys(ui.backend), QStringList{b});

        // Nor does it count once that selection has ended: by a click, or by Esc.
        ctrlClick(b);
        QCOMPARE(ui.backend->selectedCount(), 0);
        ctrlClick(a);
        QCOMPARE(selectedKeys(ui.backend), QStringList{a});
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->selectedCount(), 0);
        ctrlClick(b);
        QCOMPARE(selectedKeys(ui.backend), QStringList{b});
        pressKey(ui.window, Qt::Key_Escape);

        // A clicked photo does, and only when the selection starts.
        click(ui.window, ui.visibleTile(a));
        QCOMPARE(ui.backend->selectedCount(), 0);
        ctrlClick(b);
        QCOMPARE(selectedKeys(ui.backend), QStringList({a, b}));
        ctrlClick(a);
        QCOMPARE(selectedKeys(ui.backend), QStringList{b});
        pressKey(ui.window, Qt::Key_Escape);

        // On the current photo itself: just that one.
        click(ui.window, ui.visibleTile(a));
        ctrlClick(a);
        QCOMPARE(selectedKeys(ui.backend), QStringList{a});
        pressKey(ui.window, Qt::Key_Escape);

        // So does one the arrow keys moved to.
        pressKey(ui.window, Qt::Key_Left);
        const QString moved = focused();
        QVERIFY(moved != a && moved != b);
        ctrlClick(b);
        QStringList both{moved, b};
        both.sort();
        QCOMPARE(selectedKeys(ui.backend), both);
        pressKey(ui.window, Qt::Key_Escape);

        // Not one that was only right-clicked: its menu was about that photo alone.
        const QPoint at = sceneRect(ui.visibleTile(a)).center().toPoint();
        QTest::mouseClick(ui.window, Qt::RightButton, Qt::NoModifier, at);
        QCOMPARE(focused(), a);
        QTRY_VERIFY(ui.window->findChild<QObject *>("contextMenu")->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.window->findChild<QObject *>("contextMenu")->property("visible").toBool());
        ctrlClick(b);
        QCOMPARE(selectedKeys(ui.backend), QStringList{b});
        pressKey(ui.window, Qt::Key_Escape);

        // The tick selects its own photo only.
        click(ui.window, ui.visibleTile(a));
        QTest::mouseMove(ui.window, sceneRect(ui.visibleTile(b)).center().toPoint());
        QTRY_VERIFY(named(ui.visibleTile(b), "tileSelectTick"));
        click(ui.window, named(ui.visibleTile(b), "tileSelectTick"));
        QCOMPARE(selectedKeys(ui.backend), QStringList{b});
        pressKey(ui.window, Qt::Key_Escape);

        // A jump puts the ring on a photo nobody picked.
        click(ui.window, ui.visibleTile(a));
        ui.backend->jumpToYearMonth(2026, 11);
        const QString jumped = focused();
        QVERIFY(jumped != a);
        QTRY_VERIFY(ui.visibleTile(jumped));
        ctrlClick(a);
        QCOMPARE(selectedKeys(ui.backend), QStringList{a});
        pressKey(ui.window, Qt::Key_Escape);

        // So does the new-photos badge, also when the user had picked the newest photo.
        click(ui.window, ui.visibleTile(newest));
        QCOMPARE(ui.backend->focusedIndex(), 0);
        QVERIFY(QMetaObject::invokeMethod(ui.window, "showNewestPhotos"));
        QCOMPARE(ui.backend->focusedIndex(), 0);
        QTRY_VERIFY(ui.visibleTile(b));
        settle(ui.window);
        ctrlClick(b);
        QCOMPARE(selectedKeys(ui.backend), QStringList{b});
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #496: hovering a tile shows a tick; clicking it selects the photo and does nothing else.
    void hoverTickSelects_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("en-dark") << QString("en") << false;
        QTest::newRow("ar-light") << QString("ar") << true;
    }
    void hoverTickSelects() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        QVERIFY(ui.init("hover-tick-" + language, language, light, seedMultiYearCatalog));
        const QString a = "icloud|2026-12-1", b = "icloud|2026-12-2";
        QTRY_VERIFY(ui.visibleTile(a) && ui.visibleTile(b));
        settle(ui.window);
        auto *grid = named(ui.root, "gridList");
        auto *gridArea = named(ui.root, "gridArea");
        gridArea->setProperty("coverSupported", false); // with a GPU, columns would change a frame later
        const auto center = [&](const QString &key) { return sceneRect(ui.visibleTile(key)).center().toPoint(); };
        const auto tickOn = [&](const QString &key) { return named(ui.visibleTile(key), "tileSelectTick"); };
        QVERIFY(!named(ui.root, "tileSelectTick"));

        QTest::mouseMove(ui.window, center(a));
        QTRY_VERIFY(tickOn(a));
        const QRectF tile = sceneRect(ui.visibleTile(a));
        const QRectF target = sceneRect(tickOn(a));
        const QRectF drawn = sceneRect(named(ui.visibleTile(a), "tileHoverTick"));
        // #789: and a light wash over the whole tile, from that same one item.
        QCOMPARE(sceneRect(named(ui.visibleTile(a), "tileHoverWash")), sceneRect(ui.visibleTile(a)));
        QVERIFY(target.width() >= 24 && target.height() >= 24);
        QVERIFY(tile.contains(target) && target.contains(drawn));
        QCOMPARE(target.top(), tile.top());
        QCOMPARE(language == "ar" ? target.left() : target.right(), language == "ar" ? tile.left() : tile.right());
        QVERIFY(ui.snapshot("hover"));

        // It goes with the pointer, and away with it.
        QTest::mouseMove(ui.window, center(b));
        QTRY_VERIFY(tickOn(b));
        QVERIFY(!tickOn(a));
        QTest::mouseMove(ui.window, sceneRect(named(ui.root, "gridBar")).center().toPoint());
        QTRY_VERIFY(!named(ui.root, "tileSelectTick"));

        // A click on it selects that photo; the ones already selected stay.
        QTest::mouseMove(ui.window, center(a));
        QTRY_VERIFY(tickOn(a));
        click(ui.window, tickOn(a));
        QCOMPARE(selectedKeys(ui.backend), QStringList{a});
        QVERIFY(!named(ui.visibleTile(a), "tileHoverTick")->isVisible()); // the filled one is there now
        QTest::mouseMove(ui.window, center(b));
        QTRY_VERIFY(tickOn(b));
        click(ui.window, tickOn(b));
        QCOMPARE(selectedKeys(ui.backend), QStringList({a, b}));
        QVERIFY(!ui.backend->viewerOpen());

        // On a selected tile it deselects, and two fast clicks are two clicks, not "open".
        click(ui.window, tickOn(b));
        QCOMPARE(selectedKeys(ui.backend), QStringList{a});
        doubleClick(ui.window, tickOn(b));
        QCOMPARE(selectedKeys(ui.backend), QStringList{a});
        QVERIFY(!ui.backend->viewerOpen());
        // Shift+click means a range here, too.
        click(ui.window, tickOn(b), Qt::ShiftModifier);
        QCOMPARE(selectedKeys(ui.backend), QStringList({a, b}));
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->selectedCount(), 0);

        // Nothing while tiles pass under the resting pointer; then the tile that stopped there.
        const QPoint rest = center(b);
        QTest::mouseMove(ui.window, rest);
        QTRY_VERIFY(tickOn(b));
        auto *scroller = ui.root->findChild<QObject *>("gridWheelScroller");
        if (!scroller)
            scroller = ui.window->findChild<QObject *>("gridWheelScroller");
        QVERIFY(scroller);
        bool shownWhileMoving = false;
        const auto frames = connect(ui.window, &QQuickWindow::afterAnimating, ui.window, [&] {
            shownWhileMoving |= !scrollStopped(scroller) && named(ui.root, "tileSelectTick");
        });
        const qreal before = grid->property("contentY").toReal();
        wheelAt(ui.window, rest, -360);
        QVERIFY(!scrollStopped(scroller));
        QVERIFY(!named(ui.root, "tileSelectTick"));
        QTRY_VERIFY(scrollStopped(scroller) && grid->property("contentY").toReal() > before);
        disconnect(frames);
        QVERIFY(!shownWhileMoving);
        const auto hovered = [&](const char *what) { return gridArea->property(what).value<QQuickItem *>(); };
        QTRY_VERIFY(hovered("hoverTile") || hovered("hoverHeading"));
        QVERIFY(sceneRect(hovered("hoverTile") ? hovered("hoverTile") : hovered("hoverHeading")).contains(rest));
        if (hovered("hoverTile"))
            QVERIFY(named(hovered("hoverTile"), "tileSelectTick"));

        // Keys that move the photos under it take the tick away, too.
        pressKey(ui.window, Qt::Key_Home);
        QTRY_VERIFY(grid->property("atYBeginning").toBool() && ui.visibleTile(b));
        settle(ui.window);
        QTest::mouseMove(ui.window, center(b));
        QTRY_VERIFY(tickOn(b));
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(grid->property("contentY").toReal() > 2000);
        settle(ui.window);
        QVERIFY(!hovered("hoverTile") || sceneRect(hovered("hoverTile")).contains(rest));
        pressKey(ui.window, Qt::Key_Home);
        QTRY_VERIFY(grid->property("atYBeginning").toBool());

        // Another view under the resting pointer brings no tick from the last one.
        ui.backend->setView("favorites");
        QTRY_COMPARE(ui.backend->totalCount(), 108);
        settle(ui.window);
        if (hovered("hoverTile"))
            QVERIFY(sceneRect(hovered("hoverTile")).contains(rest));
        else
            QVERIFY(!named(ui.root, "tileSelectTick"));
        ui.backend->setView("all");
        QTRY_COMPARE(ui.backend->totalCount(), 648);

        // A view still laying its rows out can move one after the hover was worked out, with
        // the pointer at rest: the hover is worked out again, never left on a tile gone elsewhere.
        QTRY_VERIFY(ui.visibleTile(b));
        settle(ui.window);
        const QPoint over = center(b);
        QTest::mouseMove(ui.window, over);
        QTRY_VERIFY(tickOn(b));
        QQuickItem *row = hovered("hoverTile")->parentItem()->parentItem();
        QCOMPARE(row->parentItem(), grid->property("contentItem").value<QQuickItem *>());
        const qreal rowY = row->y();
        row->setY(rowY + 2 * row->height());
        settle(ui.window);
        QVERIFY(!hovered("hoverTile") || sceneRect(hovered("hoverTile")).contains(over));
        row->setY(rowY);
        settle(ui.window);
        QVERIFY(!hovered("hoverTile") || sceneRect(hovered("hoverTile")).contains(over));
        // So can a tile within its row, as one does in a right-to-left row that gets fewer photos.
        QTRY_VERIFY(tickOn(b));
        QQuickItem *moved = hovered("hoverTile");
        const qreal tileX = moved->x();
        moved->setX(tileX + 2 * moved->width());
        QVERIFY(!hovered("hoverTile") || sceneRect(hovered("hoverTile")).contains(over));
        moved->setX(tileX);
        settle(ui.window);
        QTRY_COMPARE(hovered("hoverTile"), ui.visibleTile(b));

        // The smallest tiles have no room for it.
        pressChar(ui.window, '4');
        for (int i = 0; i < 12 && gridArea->property("chromeTier").toInt() > 0; ++i)
            pressChar(ui.window, '-');
        QCOMPARE(gridArea->property("chromeTier").toInt(), 0);
        QTRY_VERIFY(gridArea->property("takesHover").toBool());
        const QString small = "icloud|2026-12-3";
        QTRY_VERIFY(ui.visibleTile(small));
        settle(ui.window);
        QTest::mouseMove(ui.window, center(small));
        QTRY_COMPARE(gridArea->property("hoverTile").value<QQuickItem *>(), ui.visibleTile(small));
        QVERIFY(!named(ui.root, "tileSelectTick"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #496: while photos are selected, a plain click takes a photo in or out.
    void plainClickWhileSelecting() {
        UiHarness ui;
        QVERIFY(ui.init("click-selecting", "en", false, seedMultiYearCatalog));
        const QString a = "icloud|2026-12-0", b = "icloud|2026-12-1", c = "icloud|2026-12-2", d = "icloud|2026-12-3";
        QTRY_VERIFY(ui.visibleTile(a) && ui.visibleTile(d));
        const auto focused = [&] { return ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()); };

        // Nothing selected: it only focuses.
        click(ui.window, ui.visibleTile(b));
        QCOMPARE(focused(), b);
        QCOMPARE(ui.backend->selectedCount(), 0);

        click(ui.window, ui.visibleTile(a), Qt::ControlModifier); // takes b along (#671)
        click(ui.window, ui.visibleTile(d));
        QCOMPARE(selectedKeys(ui.backend), QStringList({a, b, d}));
        QCOMPARE(focused(), d); // the clicked photo is the one keys act on
        click(ui.window, ui.visibleTile(d));
        QCOMPARE(selectedKeys(ui.backend), QStringList({a, b}));
        QCOMPARE(focused(), d);
        pressChar(ui.window, 'X');
        QCOMPARE(selectedKeys(ui.backend), QStringList({a, b, d}));
        pressChar(ui.window, 'X');

        // A double-click opens the photo, in the selection or not, and leaves the selection alone.
        for (const QString &key : {c, a}) {
            doubleClick(ui.window, ui.visibleTile(key));
            QTRY_VERIFY(ui.backend->viewerOpen());
            QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), key);
            QCOMPARE(selectedKeys(ui.backend), QStringList({a, b}));
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!ui.backend->viewerOpen());
            QCOMPARE(selectedKeys(ui.backend), QStringList({a, b}));
            QTRY_VERIFY(ui.visibleTile(a) && ui.visibleTile(c));
        }

        // Shift+click ranges from the last photo clicked.
        click(ui.window, ui.visibleTile(b)); // out
        click(ui.window, ui.visibleTile(b)); // and in again
        click(ui.window, ui.visibleTile(d), Qt::ShiftModifier);
        QCOMPARE(selectedKeys(ui.backend), QStringList({a, b, c, d}));

        // Deselecting the last photo ends selecting: the next click only focuses. Also when a
        // double-click's first click did, which the second puts back.
        for (const QString &key : {b, c, d})
            click(ui.window, ui.visibleTile(key));
        doubleClick(ui.window, ui.visibleTile(a));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(selectedKeys(ui.backend), QStringList{a});
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QTRY_VERIFY(ui.visibleTile(a));
        click(ui.window, ui.visibleTile(a));
        QCOMPARE(ui.backend->selectedCount(), 0);
        click(ui.window, ui.visibleTile(c));
        QCOMPARE(focused(), c);
        QCOMPARE(ui.backend->selectedCount(), 0);
        // With nothing selected a double-click selects nothing.
        doubleClick(ui.window, ui.visibleTile(b));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->selectedCount(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #496: a day's heading selects the day.
    void selectDayFromItsHeading_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("en-dark") << QString("en") << false;
        QTest::newRow("ar-light") << QString("ar") << true;
    }
    void selectDayFromItsHeading() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        QVERIFY(ui.init("select-day-" + language, language, light, seedMultiYearCatalog));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-11-0"));
        settle(ui.window);
        auto *grid = named(ui.root, "gridList");
        // The heading row of November's photos: the row above its first tile.
        const auto heading = [&] {
            return findItem(grid, [&](QQuickItem *i) {
                return i->property("isHeader").toBool() && i->property("localDay").toInt() == 20261115 && inViewport(i, grid);
            });
        };
        const auto button = [&] { return named(heading(), "daySelectButton"); };
        const QString select = QCoreApplication::translate("Main", "Select Day");
        const QString deselect = QCoreApplication::translate("Main", "Deselect Day");
        QStringList november;
        for (int i = 0; i < 6; ++i)
            november << QStringLiteral("icloud|2026-11-%1").arg(i);
        QVERIFY(heading());
        QVERIFY(!named(ui.root, "daySelectButton"));

        click(ui.window, ui.visibleTile("icloud|2026-12-1"), Qt::ControlModifier);
        const QRectF row = sceneRect(heading());
        QTest::mouseMove(ui.window, row.center().toPoint());
        QTRY_VERIFY(button());
        QCOMPARE(button()->property("text").toString(), select);
        settle(ui.window);
        const QRectF at = sceneRect(button());
        QVERIFY(row.contains(at));
        QVERIFY2(qAbs(language == "ar" ? at.left() - row.left() : row.right() - at.right()) < 1, "not at the trailing end");

        // One change for the whole day, next to what was selected; the bar counts them.
        QSignalSpy changed(ui.backend.get(), &chitra::Backend::selectionChanged);
        click(ui.window, button());
        QCOMPARE(changed.count(), 1);
        QCOMPARE(selectedKeys(ui.backend), november + QStringList{"icloud|2026-12-1"});
        if (language == "en")
            QVERIFY(named(ui.root, "selectionCountLabel")->property("text").toString().startsWith("7 "));
        QCOMPARE(button()->property("text").toString(), deselect);
        QVERIFY(ui.snapshot("day-selected"));

        // It stays while the day is selected, wherever the pointer is, and no longer.
        QTest::mouseMove(ui.window, sceneRect(named(ui.root, "gridBar")).center().toPoint());
        QTRY_VERIFY(!named(ui.root, "gridArea")->property("hoverHeading").value<QQuickItem *>());
        QVERIFY(button() && button()->isVisible());
        click(ui.window, ui.visibleTile("icloud|2026-11-2"));
        QTRY_VERIFY(!button());
        click(ui.window, ui.visibleTile("icloud|2026-11-2"));
        QTRY_VERIFY(button());
        settle(ui.window);
        click(ui.window, button());
        QCOMPARE(selectedKeys(ui.backend), QStringList{"icloud|2026-12-1"});
        QCOMPARE(button()->property("text").toString(), select); // still under the pointer
        QTest::mouseMove(ui.window, sceneRect(named(ui.root, "gridBar")).center().toPoint());
        QTRY_VERIFY(!button());

        // Without the pointer: Shift+X is the day of the focused photo, here November's.
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2026-11-2"));
        pressKey(ui.window, Qt::Key_X, Qt::ShiftModifier);
        QCOMPARE(selectedKeys(ui.backend), november + QStringList{"icloud|2026-12-1"});
        QTRY_VERIFY(button() && button()->property("text").toString() == deselect);
        pressKey(ui.window, Qt::Key_X, Qt::ShiftModifier);
        QCOMPARE(selectedKeys(ui.backend), QStringList{"icloud|2026-12-1"});
        QVERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #494: selected photos turn the bar into one for them, in its place.
    void selectionBarReplacesTheBar_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<int>("width");
        QTest::newRow("en-dark-wide") << QString("en") << false << 1500;
        QTest::newRow("ar-light-wide") << QString("ar") << true << 1500;
        QTest::newRow("de-dark-smallest") << QString("de") << false << 720;
    }
    void selectionBarReplacesTheBar() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(int, width);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("selection-bar-%1-%2").arg(language).arg(width), language, light, seedOneNewPhoto));
        QTRY_COMPARE(ui.backend->newPhotoCount(), 1);
        ui.window->resize(width, 700);
        QTRY_COMPARE(ui.root->width(), qreal(width));
        settle(ui.window);
        const QStringList keys{"icloud|2026-12-0", "icloud|2026-12-1", "icloud|2026-12-2"};
        // Without a sidecar that allows writes there is no Favorite and no Delete.
        const QStringList selection{"selectionClearButton", "selectionCountLabel", "selectionCopyButton",
                                    "exportButton", "gridInfoButton"};
        const QStringList rest{"viewHeading", "photoCountLabel", "newPhotosBadge", "searchBox", "gridInfoButton"};
        auto *switcher = named(ui.root, "granularitySwitcher");
        auto *badge = named(ui.root, "newPhotosBadge");
        const auto barColor = [&] {
            const QRectF bar = sceneRect(named(ui.root, "gridBar"));
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((QPointF(bar.center().x(), bar.top() + 3) * frame.devicePixelRatio()).toPoint());
        };
        QTRY_VERIFY(ui.visibleTile(keys[0]) && ui.visibleTile(keys[2]));
        verifyBar(ui, rest);
        if (QTest::currentTestFailed())
            return;
        QVERIFY(switcher->isVisible());
        const QColor quiet = barColor();
        const QRectF firstTile = sceneRect(ui.visibleTile(keys[0]));

        for (int i = 0; i < keys.size(); ++i) {
            click(ui.window, ui.visibleTile(keys[i]), Qt::ControlModifier);
            QCOMPARE(ui.backend->selectedCount(), i + 1);
        }
        verifyBar(ui, selection);
        if (QTest::currentTestFailed())
            return;
        QVERIFY(!switcher->isVisible());
        QCOMPARE(sceneRect(ui.visibleTile(keys[0])), firstTile);
        QVERIFY2(barColor() != quiet, qPrintable(quiet.name()));
        if (language != "ar")
            QVERIFY(named(ui.root, "selectionCountLabel")->property("text").toString().startsWith("3 "));
        QVERIFY(ui.snapshot("selected"));

        // "/" takes the bar to search from, and leaving the field gives it back.
        pressChar(ui.window, '/');
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        verifyBar(ui, width > 1000 ? QStringList{"viewHeading", "photoCountLabel", "searchBox", "gridInfoButton"}
                                   : QStringList{"viewHeading", "searchBox", "gridInfoButton"});
        if (QTest::currentTestFailed())
            return;
        QCOMPARE(barColor(), quiet);
        clearSearch(ui.window, ui.root); // Esc closes the shelf under the bar (#697), and another leaves the field
        QCOMPARE(ui.backend->selectedCount(), 3);
        verifyBar(ui, selection);
        if (QTest::currentTestFailed())
            return;

        const QString out = ui.dir.filePath("exported");
        QVERIFY(QDir().mkpath(out));
        ui.picker.enqueueDirectory(out);
        click(ui.window, named(ui.root, "exportButton"));
        QTRY_VERIFY(ui.window->findChild<QObject *>("exportDialog")->property("opened").toBool());
        click(ui.window, named(ui.root, "exportFormat_original"));
        click(ui.window, named(ui.root, "exportConfirmButton"));
        QTRY_COMPARE(QDir(out).entryList(QDir::Files, QDir::Name),
                     QStringList({"2026-12-0.png", "2026-12-1.png", "2026-12-2.png"}));

        click(ui.window, named(ui.root, "selectionClearButton"));
        QCOMPARE(ui.backend->selectedCount(), 0);
        verifyBar(ui, rest);
        if (QTest::currentTestFailed())
            return;
        QVERIFY(switcher->isVisible());
        QCOMPARE(sceneRect(ui.visibleTile(keys[0])), firstTile);

        // Selecting by keyboard hides a badge that had it: the keys go to the photos.
        badge->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(badge->hasActiveFocus());
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), ui.backend->totalCount());
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->selectedCount(), 0);
        verifyBar(ui, rest);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The sidecar of the write tests, for a window that then shows `count` seedSelectable photos.
    static void openSelectable(UiHarness &ui, const QString &name, const QString &language, bool light, int count) {
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(writeFile(ui.dir.filePath("favorite.albums"), {})); // it allows albums too
        QVERIFY(ui.init(name, language, light,
                        [count](const QString &data, const QString &root) { return seedSelectable(data, root, count); },
                        script, true));
        QTRY_VERIFY(ui.backend->canFavorite() && ui.backend->canDelete());
        QTRY_COMPARE(ui.backend->totalCount(), count);
        QTRY_VERIFY(ui.visibleTile("icloud|sel-002"));
    }
    // The asset ids of every write the sidecar was sent.
    static QList<QStringList> sentWrites(const UiHarness &ui) {
        QFile log(ui.dir.filePath("favorite.commands"));
        QList<QStringList> writes;
        if (log.open(QIODevice::ReadOnly)) {
            for (const QByteArray &line : log.readAll().split('\n')) {
                if (!line.isEmpty())
                    writes << QJsonDocument::fromJson(line).object().value("asset_ids").toVariant().toStringList();
            }
        }
        return writes;
    }
    static QList<QUrl> copiedFiles() {
        const QMimeData *data = QGuiApplication::clipboard()->mimeData();
        return data ? data->urls() : QList<QUrl>();
    }
    static void selectTiles(UiHarness &ui, const QStringList &ids) {
        for (const QString &id : ids) {
            QTRY_VERIFY(ui.visibleTile("icloud|" + id));
            click(ui.window, ui.visibleTile("icloud|" + id), Qt::ControlModifier);
        }
        QCOMPARE(ui.backend->selectedCount(), ids.size());
        settle(ui.window);
    }

    // #604: Years and Months show cards, so the photo last focused in the grid isn't on screen:
    // F and Del leave it alone. A selection made before switching is still acted on.
    void writeKeysTakeNoUnseenPhotoInYearsAndMonths_data() {
        QTest::addColumn<QString>("granularity");
        QTest::newRow("years") << QString("years");
        QTest::newRow("months") << QString("months");
    }
    void writeKeysTakeNoUnseenPhotoInYearsAndMonths() {
        QFETCH(QString, granularity);
        UiHarness ui;
        openSelectable(ui, "unseen-write-target-" + granularity, "en", false, 30);
        if (QTest::currentTestFailed())
            return;
        auto *dialog = ui.window->findChild<QObject *>("deleteDialog");
        QVERIFY(dialog);
        const auto enabled = [&](const QVariantMap &target) { return target.value("enabled").toBool(); };
        const char cardsKey = granularity == "years" ? '1' : '2';

        click(ui.window, ui.visibleTile("icloud|sel-002"));
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|sel-002"));
        QCOMPARE(ui.backend->selectedCount(), 0);
        QVERIFY(enabled(ui.backend->favoriteTarget()) && enabled(ui.backend->deleteTarget()));

        pressChar(ui.window, cardsKey);
        QTRY_COMPARE(ui.backend->gridGranularity(), granularity);
        settle(ui.window);
        QVERIFY(!enabled(ui.backend->favoriteTarget()));
        QVERIFY(!enabled(ui.backend->deleteTarget()));
        QCOMPARE(ui.backend->favoriteTarget().value("count").toInt(), 0);
        pressChar(ui.window, 'F');
        pressKey(ui.window, Qt::Key_Delete);
        settle(ui.window);
        QVERIFY(!dialog->property("visible").toBool());

        // Back in the grid the photo is on screen again, and so is the target.
        pressChar(ui.window, '3');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QTRY_VERIFY(enabled(ui.backend->favoriteTarget()));
        QCOMPARE(ui.backend->favoriteTarget().value("compositeKey").toString(), QString("icloud|sel-002"));

        // A selection made here still counts on the cards. The sidecar logs commands in order:
        // this one is the first, so the F pressed with nothing selected sent none.
        click(ui.window, ui.visibleTile("icloud|sel-000")); // the current photo joins the selection (#671)
        selectTiles(ui, {"sel-000", "sel-003"});
        pressChar(ui.window, cardsKey);
        QTRY_COMPARE(ui.backend->gridGranularity(), granularity);
        QCOMPARE(ui.backend->selectedCount(), 2);
        QVERIFY(enabled(ui.backend->favoriteTarget()));
        pressChar(ui.window, 'F');
        QTRY_COMPARE(sentWrites(ui).size(), 1);
        QStringList sent = sentWrites(ui).first();
        sent.sort();
        QCOMPARE(sent, QStringList({"sel-000", "sel-003"}));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #501: Favorite, Copy, Export and Delete act on the whole selection.
    void selectionActions_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<int>("width");
        QTest::newRow("en-dark-wide") << QString("en") << false << 1500;
        QTest::newRow("de-light-smallest") << QString("de") << true << 720;
        QTest::newRow("ru-dark-smallest") << QString("ru") << false << 720;
        QTest::newRow("ar-light-smallest") << QString("ar") << true << 720;
    }
    void selectionActions() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(int, width);
        UiHarness ui;
        openSelectable(ui, QStringLiteral("selection-actions-%1").arg(language), language, light, 30);
        if (QTest::currentTestFailed())
            return;
        const auto mode = [&](const char *value) { return writeFile(ui.dir.filePath("favorite.mode"), value); };
        const auto idle = [&] { return ui.backend->favoriteTarget().value("enabled").toBool(); };
        ui.window->resize(width, 700);
        QTRY_COMPARE(ui.root->width(), qreal(width));
        settle(ui.window);
        const QStringList three{"sel-000", "sel-001", "sel-002"};
        // What the tiles on screen show, not only the model behind them.
        const auto hearts = [&] {
            QString shown;
            for (const QString &id : three) {
                auto *tile = ui.visibleTile("icloud|" + id);
                shown += tile && tile->property("isFavorite").toBool() ? "1" : "0";
            }
            return shown;
        };
        const auto stored = [&] {
            QString in;
            for (const QString &id : three)
                in += ui.backend->database()->getAsset("icloud", id)->isFavorite() ? "1" : "0";
            return in;
        };
        selectTiles(ui, three);
        if (QTest::currentTestFailed())
            return;
        verifyBar(ui, {"selectionClearButton", "selectionCountLabel", "selectionFavoriteButton", "selectionAlbumButton",
                       "selectionCopyButton", "exportButton", "selectionDeleteButton", "gridInfoButton"});
        if (QTest::currentTestFailed())
            return;
        QVERIFY(!named(ui.root, "selectionCountLabel")->property("truncated").toBool());
        QVERIFY(ui.snapshot("bar"));
        auto *heart = named(ui.root, "selectionFavoriteButton");
        auto *trash = named(ui.root, "selectionDeleteButton");
        if (language == "en") {
            for (const auto &[name, tip] : QList<QPair<const char *, QString>>{
                     {"selectionFavoriteButton", "Add 3 Photos to Favorites (F)"},
                     {"selectionAlbumButton", "Add 3 Photos to an Album… (A)"}, {"selectionCopyButton", "Copy 3 Photos (Ctrl+C)"},
                     {"exportButton", "Export 3 Photos… (Ctrl+S)"}, {"selectionDeleteButton", "Delete 3 Photos (Del)"}}) {
                auto *button = named(ui.root, name);
                QCOMPARE(QQmlProperty(button, "ToolTip.text", qmlContext(button)).read().toString(), tip);
                QVERIFY(tip.startsWith(QAccessible::queryAccessibleInterface(button)->text(QAccessible::Name)));
            }
        }

        // Mixed: only the two that aren't favorites are sent. They show it before iCloud answers.
        QVERIFY(!heart->property("checked").toBool());
        QCOMPARE(hearts(), QString("010"));
        QVERIFY(mode("hold"));
        click(ui.window, heart);
        QTRY_COMPARE(hearts(), QString("111"));
        QVERIFY(heart->property("checked").toBool());
        QVERIFY(!heart->isEnabled() && !trash->isEnabled()); // one change at a time
        QCOMPARE(stored(), QString("010"));
        QVERIFY(writeFile(ui.dir.filePath("favorite.release"), "release"));
        QTRY_VERIFY(idle());
        QCOMPARE(stored(), QString("111"));
        QCOMPARE(hearts(), QString("111"));
        QCOMPARE(sentWrites(ui).last(), (QStringList{"sel-000", "sel-002"}));
        QCOMPARE(ui.backend->selectedCount(), 3);

        // All favorites: the shortcut takes it from all of them, wherever the focus is.
        QVERIFY(mode("success"));
        ui.backend->setFocusedIndex(5);
        pressChar(ui.window, 'f');
        QTRY_COMPARE(stored(), QString("000"));
        QTRY_VERIFY(idle());
        QCOMPARE(hearts(), QString("000"));
        QCOMPARE(sentWrites(ui).last(), three);

        // iCloud refuses one: that heart alone goes back.
        QVERIFY(mode("partial:sel-001"));
        click(ui.window, heart);
        QTRY_VERIFY(!ui.backend->errorMessage().isEmpty());
        QTRY_VERIFY(idle());
        QCOMPARE(hearts(), QString("101"));
        QCOMPARE(stored(), QString("101"));
        if (language == "en")
            QCOMPARE(ui.backend->errorMessage(), QString("Couldn’t favorite 1 photo"));
        ui.backend->clearNotice();
        QVERIFY(mode("success"));

        // Copy: files with their own names and bytes.
        QGuiApplication::clipboard()->clear();
        click(ui.window, named(ui.root, "selectionCopyButton"));
        QTRY_COMPARE(copiedFiles().size(), 3);
        for (int i = 0; i < 3; ++i) {
            const QString path = copiedFiles().at(i).toLocalFile();
            QCOMPARE(QFileInfo(path).fileName(), three[i] + ".PNG");
            QCOMPARE(QImage(path).pixelColor(4, 4).name(), QColor::fromHsv(i * 9, 200, 200).name());
        }
        if (language == "en")
            QTRY_COMPARE(ui.backend->noticeMessage(), QString("Copied 3 photos"));

        const QString out = ui.dir.filePath("exported");
        QVERIFY(QDir().mkpath(out));
        ui.picker.enqueueDirectory(out);
        pressKey(ui.window, Qt::Key_S, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(QDir(out).entryList(QDir::Files, QDir::Name), QStringList({"sel-000.PNG", "sel-001.PNG", "sel-002.PNG"}));

        // A few ask too, while there is no Undo: Return keeps them, and nothing is sent.
        auto *dialog = ui.window->findChild<QObject *>("deleteDialog");
        ui.backend->setFocusedIndex(1);
        const auto before = sentWrites(ui).size();
        click(ui.window, trash);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "deleteCancelButton")->hasActiveFocus());
        // The count as the language writes it: Arabic may use its own digits.
        QVERIFY(named(ui.root, "deleteDialogText")->property("text").toString().contains(QLocale().toString(3)));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QCOMPARE(ui.backend->totalCount(), 30);
        QCOMPARE(ui.backend->selectedCount(), 3);
        QCOMPARE(sentWrites(ui).size(), before);
        // Confirmed: the grid, the selection and the focus follow.
        click(ui.window, trash);
        QTRY_VERIFY(dialog->property("opened").toBool());
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_COMPARE(ui.backend->totalCount(), 27);
        QCOMPARE(sentWrites(ui).last(), three);
        QCOMPARE(ui.backend->selectedCount(), 0);
        QVERIFY(!trash->isVisible());
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|sel-003"));
        if (language == "en")
            QCOMPARE(ui.backend->noticeMessage(), QString("3 photos deleted"));

        // Many: the question still fits a small window, with its count.
        ui.window->resize(width, 480);
        QTRY_COMPARE(ui.root->height(), 480.0);
        const auto writes = sentWrites(ui).size();
        QTRY_VERIFY(idle());
        for (const bool confirm : {false, true}) {
            pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
            QCOMPARE(ui.backend->selectedCount(), 27);
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(dialog->property("opened").toBool());
            auto *cancel = named(ui.root, "deleteCancelButton");
            auto *remove = named(ui.root, "deleteConfirmButton");
            auto *text = named(ui.root, "deleteDialogText");
            QTRY_VERIFY(cancel->hasActiveFocus());
            settle(ui.window);
            QVERIFY(text->property("text").toString().contains(QLocale().toString(27)));
            const QRectF window(0, 0, ui.root->width(), ui.root->height());
            for (QQuickItem *item : {text, cancel, remove, qobject_cast<QQuickItem *>(dialog->property("background").value<QObject *>())})
                QVERIFY2(item && window.contains(sceneRect(item)), qPrintable(item ? item->objectName() : "background"));
            if (!confirm)
                QVERIFY(ui.snapshot("dialog"));
            if (confirm)
                click(ui.window, remove);
            else
                pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(!dialog->property("opened").toBool());
            if (!confirm) {
                QCOMPARE(ui.backend->totalCount(), 27);
                QCOMPARE(sentWrites(ui).size(), writes);
            }
        }
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QCOMPARE(sentWrites(ui).last().size(), 27);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #501: the menu of a selection has the same actions, a refused delete keeps its photo selected,
    // and a write takes at most 500 photos.
    void selectionMenuAndLimit() {
        UiHarness ui;
        openSelectable(ui, "selection-menu", "en", false, 510);
        if (QTest::currentTestFailed())
            return;
        auto *menu = ui.window->findChild<QObject *>("contextMenu");
        const auto choose = [&](const QString &id) {
            rightClick(ui.window, ui.visibleTile("icloud|sel-001"));
            QTRY_VERIFY(menu->property("opened").toBool());
            settle(ui.window);
            auto *item = named(ui.root, "contextMenuItem_" + id.toUtf8());
            QVERIFY2(item && item->isVisible() && item->isEnabled(), qPrintable(id));
            click(ui.window, item);
            QTRY_VERIFY(!menu->property("opened").toBool());
        };
        selectTiles(ui, {"sel-000", "sel-001"});
        if (QTest::currentTestFailed())
            return;
        choose("favorite");
        QTRY_VERIFY(ui.backend->database()->getAsset("icloud", "sel-000")->isFavorite());
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());
        QGuiApplication::clipboard()->clear();
        choose("copy");
        QTRY_COMPARE(copiedFiles().size(), 2);
        QVERIFY(writeFile(ui.dir.filePath("favorite.mode"), "partial:sel-001"));
        choose("delete");
        QTRY_VERIFY(ui.window->findChild<QObject *>("deleteDialog")->property("opened").toBool());
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_COMPARE(ui.backend->totalCount(), 509);
        QCOMPARE(ui.backend->errorMessage(), QString("Couldn’t delete 1 photo"));
        QCOMPARE(ui.backend->rowModel()->indexForKey("icloud|sel-000"), -1);
        QCOMPARE(ui.backend->selectedCount(), 1);
        QVERIFY(ui.backend->isSelected(ui.backend->rowModel()->indexForKey("icloud|sel-001")));

        // More than 500: neither button nor key does anything, and the buttons say why.
        const auto writes = sentWrites(ui).size();
        ui.backend->clearNotice();
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 509);
        settle(ui.window);
        for (const char *name : {"selectionFavoriteButton", "selectionAlbumButton", "selectionDeleteButton"}) {
            auto *button = named(ui.root, name);
            QVERIFY2(button->isVisible() && !button->isEnabled(), name);
            QTest::mouseMove(ui.window, sceneRect(button).center().toPoint());
            const auto shown = [&] {
                auto *tip = QQmlProperty(button, "ToolTip.toolTip", qmlContext(button)).read().value<QObject *>();
                return tip && tip->property("visible").toBool() ? tip->property("text").toString() : QString();
            };
            QTRY_VERIFY2(shown().startsWith("Select up to 500 photos at a time"), qPrintable(shown()));
            click(ui.window, button);
        }
        QVERIFY(named(ui.root, "selectionCopyButton")->isEnabled() && named(ui.root, "exportButton")->isEnabled());
        pressChar(ui.window, 'f');
        pressChar(ui.window, 'a');
        pressKey(ui.window, Qt::Key_Delete);
        settle(ui.window);
        QVERIFY(!ui.window->findChild<QObject *>("deleteDialog")->property("opened").toBool());
        QVERIFY(ui.backend->albumPicker()->idle());
        rightClick(ui.window, ui.visibleTile("icloud|sel-001"));
        QTRY_VERIFY(menu->property("opened").toBool());
        settle(ui.window);
        auto *addToAlbum = named(ui.root, "contextMenuItem_addToAlbum");
        QVERIFY(addToAlbum && addToAlbum->isVisible() && !addToAlbum->isEnabled());
        QCOMPARE(QAccessible::queryAccessibleInterface(addToAlbum)->text(QAccessible::Name),
                 QString("Select up to 500 photos at a time"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QCOMPARE(ui.backend->selectedCount(), 509);
        QCOMPARE(sentWrites(ui).size(), writes);
        for (int i = 1; i < 10; ++i)
            click(ui.window, ui.visibleTile(QString("icloud|sel-%1").arg(i, 3, 10, QLatin1Char('0'))), Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 500);
        QVERIFY(named(ui.root, "selectionFavoriteButton")->isEnabled() && named(ui.root, "selectionDeleteButton")->isEnabled());

        // The sidecar goes, and with it what only it can do.
        QVERIFY(writeFile(ui.dir.filePath("favorite.mode"), "crash"));
        pressChar(ui.window, 'f');
        QTRY_VERIFY(!ui.backend->canFavorite());
        settle(ui.window);
        QVERIFY(!named(ui.root, "selectionFavoriteButton")->isVisible() && !named(ui.root, "selectionDeleteButton")->isVisible());
        QVERIFY(!ui.backend->rowModel()->assetAt(ui.backend->rowModel()->indexForKey("icloud|sel-020")).value("isFavorite").toBool());
        // A thumbnail still waiting for the sidecar fails with it, and says so; nothing else may.
        ui.warnings.removeIf([](const QString &warning) { return warning.contains("Source disconnected"); });
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #546: when a reflowed tile holds its previous pixels past the 180 ms grace timer,
    // dropping the hold must hide the stale texture via opacity without toggling
    // QQuickImageBase::retainWhileLoading off (which cancels pendingPix in Qt 6.8+ and
    // leaves the tile permanently stuck in Image.Loading).
    void gridZoomReassignedTileRecoversAfterGraceTimerExpires() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        if (QLibraryInfo::version() < QVersionNumber(6, 8))
            QSKIP("Image.retainWhileLoading needs Qt 6.8");
        UiHarness ui;
        const QString green = ui.dir.filePath("green.png");
        const QString blue = ui.dir.filePath("blue.png");
        const QString release = ui.dir.filePath("release");
        QVERIFY(saveSolidPng(green, QColor("#208050")));
        QVERIFY(saveSolidPng(blue, QColor("#2050d0")));
        const QString mock = heldThumbSidecar(ui.dir.path(), "blue.png");
        QVERIFY(!mock.isEmpty());

        const int count = 60;
        QStringList ids;
        for (int i = 0; i < count; ++i)
            ids << QStringLiteral("gr-%1").arg(i);
        const auto seed = [&](const QString &data, const QString &root) {
            if (!seedThumbPhotos(data, ids))
                return false;
            for (int i = 0; i < count; i += 3) {
                if (cacheThumb(data, root, ids.at(i), green).isEmpty())
                    return false;
            }
            return true;
        };
        QVERIFY(ui.init("grid-zoom-grace-recover", "en", false, seed, mock, true));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        const auto key = [](int i) { return QStringLiteral("icloud|gr-%1").arg(i); };
        const int cols = gridArea->property("computedColumns").toInt();
        QVERIFY(cols >= 5 && 2 * cols < count);
        int first = cols;
        while (first % 3 != 0)
            ++first;
        ui.verifyTileRenderedColor(key(first), isGreenPixel, "the tile starts green");
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        QPointer<QQuickItem> tile = ui.visibleTile(key(first));
        QVERIFY(tile);
        const int decodeBefore = gridArea->property("settledDecodePixels").toInt();
        const int tileBefore = qRound(gridArea->property("tileSize").toDouble());
        const int gapBefore = qRound(gridArea->property("tileGap").toDouble());
        const int usableBefore = gridArea->property("usableWidth").toInt();
        const int targetUsable = (cols - 1) * tileBefore + (cols - 2) * gapBefore;
        // Resize narrower so the column count drops by 1 while tileSize (and therefore
        // sourceSize) stays identical, ensuring nothing masks a cancelled load.
        ui.window->resize(ui.window->width() - (usableBefore - targetUsable), ui.window->height());
        QCoreApplication::processEvents();
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() < cols);
        QCOMPARE(gridArea->property("targetDecodePixels").toInt(), decodeBefore);
        QCOMPARE(gridArea->property("settledDecodePixels").toInt(), decodeBefore);
        const QString reassignedKey = tile->property("compositeKey").toString();
        QVERIFY(reassignedKey != key(first) && !reassignedKey.isEmpty());
        auto *thumb = named(tile, "tileThumbnail");
        QVERIFY(thumb);
        QCOMPARE(thumb->property("status").toInt(), 2); // Image.Loading

        // Let the 180 ms grace timer expire while the fake sidecar still holds the download
        // (don't assert holdingPrevious before expiry: slow runners can cross 180 ms during resize).
        QTRY_VERIFY(!thumb->property("holdingPrevious").toBool() && thumb->property("delayedLoad").toBool());
        QCOMPARE(thumb->property("status").toInt(), 2);
        QCOMPARE(thumb->opacity(), 0.0);

        // Once the thumbnail arrives, the in-flight request must still complete and render blue.
        QVERIFY(writeFile(release, "go"));
        QTRY_COMPARE(thumb->property("status").toInt(), 1); // Image.Ready
        QTRY_COMPARE(thumb->opacity(), 1.0);
        ui.verifyTileRenderedColor(reassignedKey, isBluePixel, "reassigned tile renders blue after grace timeout");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #546: visible grid tiles must render arriving thumbnails across Loading, Error, and
    // Loading-to-Error arrival races without staying blank.
    void gridTilesRenderArrivingThumbnailsAcrossStates() {
        UiHarness ui;
        const QString red = ui.dir.filePath("red.png");
        const QString blue = ui.dir.filePath("blue.png");
        const QString green = ui.dir.filePath("green.png");
        const QString goLoading = ui.dir.filePath("go-loading");
        const QString goError = ui.dir.filePath("go-error");
        const QString failRace = ui.dir.filePath("fail-race");
        const QString raceAsked = ui.dir.filePath("race-asked");
        QVERIFY(saveSolidPng(red, QColor("#d02040")));
        QVERIFY(saveSolidPng(blue, QColor("#2050d0")));
        QVERIFY(saveSolidPng(green, QColor("#208050")));
        const QString mock = fakeSidecar(ui.dir.path(), kDeliverThumb + R"PY(
import sqlite3
def cached(aid, png):
    rel = stage(aid, here / png)
    con = sqlite3.connect(args[args.index('--db') + 1])
    con.execute('INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) '
                'VALUES (?, "thumb", ?, ?, 1)', ('t-' + aid, rel, (cache / rel).stat().st_size))
    con.commit()
    con.close()
    return rel
def wait_for(name):
    while not (here / name).exists():
        time.sleep(0.01)
def failed(aid, reason):
    return dict(event='asset_failed', asset_id=aid, tier='thumb', reason=reason)
def loading():
    wait_for('go-loading')
    emit(**thumb_ready('arr-loading', cached('arr-loading', 'red.png')))
def error():
    emit(**failed('arr-error', 'injected-error'))
    wait_for('go-error')
    emit(**thumb_ready('arr-error', cached('arr-error', 'blue.png')))
def race():
    (here / 'race-asked').write_text('asked')
    wait_for('fail-race')
    rel = cached('arr-race', 'green.png')
    # Write asset_failed and asset_ready together so SyncBridge reads both in one
    # GUI-thread pass: onAssetFailed drops the waiter and queues Image.Error, then
    # asset_ready emits assetThumbReady while the tile is still in Image.Loading.
    emit_together(failed('arr-race', 'injected-race-error'), thumb_ready('arr-race', rel))
started = set()
def fetch(msg):
    if msg['tier'] != 'thumb':
        return
    for aid in msg['asset_ids']:
        if aid not in started:
            started.add(aid)
            run = {'arr-loading': loading, 'arr-error': error, 'arr-race': race}.get(aid)
            if run:
                threading.Thread(target=run, daemon=True).start()
serve(auth_resume=lambda msg: auth(apple_id=''), fetch_assets=fetch)
)PY");
        QVERIFY(!mock.isEmpty());

        const auto seed = [](const QString &data, const QString &) {
            return seedThumbPhotos(data, {"arr-loading", "arr-error", "arr-race"});
        };

        QVERIFY(ui.init("grid-arrival-states", "en", false, seed, mock, true));
        QTRY_VERIFY(ui.visibleTile("icloud|arr-loading")
                    && ui.visibleTile("icloud|arr-error")
                    && ui.visibleTile("icloud|arr-race"));
        auto *loadingTile = ui.visibleTile("icloud|arr-loading");
        auto *errorTile = ui.visibleTile("icloud|arr-error");
        auto *raceTile = ui.visibleTile("icloud|arr-race");
        auto *loadingImg = named(loadingTile, "tileThumbnail");
        auto *errorImg = named(errorTile, "tileThumbnail");
        auto *raceImg = named(raceTile, "tileThumbnail");
        QVERIFY(loadingImg && errorImg && raceImg);

        // Wait until arr-loading and arr-race are in Image.Loading and arr-error has reached Image.Error.
        QTRY_COMPARE(loadingImg->property("status").toInt(), 2); // Image.Loading
        QTRY_COMPARE(errorImg->property("status").toInt(), 3);   // Image.Error
        QTRY_COMPARE(raceImg->property("status").toInt(), 2);    // Image.Loading
        QTRY_VERIFY(QFile::exists(raceAsked));

        // 1) Loading state: sidecar delivers directly to the live waiter -> renders red.
        QVERIFY(writeFile(goLoading, "go"));
        QTRY_COMPARE(loadingImg->property("status").toInt(), 1);
        QTRY_COMPARE(loadingImg->opacity(), 1.0);
        ui.verifyTileRenderedColor("icloud|arr-loading", isRedPixel, "tile in Loading renders red on arrival");

        // 2) Error state: sidecar delivers after an earlier failure -> tile retries and renders blue.
        QVERIFY(writeFile(goError, "go"));
        QTRY_COMPARE(errorImg->property("status").toInt(), 1);
        QTRY_COMPARE(errorImg->opacity(), 1.0);
        ui.verifyTileRenderedColor("icloud|arr-error", isBluePixel, "tile in Error retries and renders blue on arrival");

        // 3) Loading-to-Error race driven through the real sidecar pipe: asset_failed removes
        // the waiter and queues Image.Error, then asset_ready immediately emits assetThumbReady
        // while the tile is still in Image.Loading. It must not change source before Image.Error
        // arrives, and must then retry once and render green.
        QSignalSpy raceSourceSpy(raceImg, SIGNAL(sourceChanged(QUrl)));
        QVERIFY(raceSourceSpy.isValid());
        bool sawArrivalWhileLoading = false;
        connect(ui.backend.get(), &chitra::Backend::assetThumbReady, raceImg, [&](const QString &key) {
            if (key != QLatin1String("icloud|arr-race"))
                return;
            // PreviewPreparation emits a second assetThumbReady asynchronously once it writes
            // the preview (#749); assert the Loading-to-Error invariant on the first arrival
            // and verify any subsequent preview arrival never triggers a second reload.
            if (!sawArrivalWhileLoading) {
                QCOMPARE(raceImg->property("status").toInt(), 2); // still Loading when arrival fires
                QCOMPARE(raceSourceSpy.count(), 0);               // in-flight request not cancelled
                sawArrivalWhileLoading = true;
            } else {
                QVERIFY(raceSourceSpy.count() <= 1);
            }
        });

        QVERIFY(writeFile(failRace, "fail"));
        QTRY_COMPARE(raceImg->property("status").toInt(), 1);
        QTRY_COMPARE(raceImg->opacity(), 1.0);
        QVERIFY(sawArrivalWhileLoading);
        QCOMPARE(raceSourceSpy.count(), 1);
        ui.verifyTileRenderedColor("icloud|arr-race", isGreenPixel, "tile renders green after Loading-to-Error arrival race");

        ui.warnings.removeIf([](const QString &w) {
            return w.contains("injected-error") || w.contains("injected-race-error");
        });
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #546: Years/Months HeroImage must also recover from a Loading-to-Error arrival race
    // driven through the sidecar without restarting its in-flight request prematurely.
    void heroImageRecoversFromLoadingToErrorArrivalRace() {
        UiHarness ui;
        ui.configText = "[grid]\ndefault_view = \"months\"\n";
        const QString green = ui.dir.filePath("hero-green.png");
        const QString failRace = ui.dir.filePath("hero-fail-race");
        const QString raceAsked = ui.dir.filePath("hero-race-asked");
        QVERIFY(saveSolidPng(green, QColor("#208050")));
        const QString mock = fakeSidecar(ui.dir.path(), kDeliverThumb + R"PY(
import sqlite3
def hero():
    (here / 'hero-race-asked').write_text('asked')
    while not (here / 'hero-fail-race').exists():
        time.sleep(0.01)
    rel = stage('hero-0', here / 'hero-green.png')
    con = sqlite3.connect(args[args.index('--db') + 1])
    con.execute('INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) '
                'VALUES (?, "thumb", ?, ?, 1)', ('t-hero-0', rel, (cache / rel).stat().st_size))
    con.commit()
    con.close()
    emit_together(dict(event='asset_failed', asset_id='hero-0', tier='thumb', reason='injected-hero-race-error'),
                  thumb_ready('hero-0', rel))
started = False
def fetch(msg):
    global started
    if msg['tier'] == 'thumb' and 'hero-0' in msg['asset_ids'] and not started:
        started = True
        threading.Thread(target=hero, daemon=True).start()
serve(auth_resume=lambda msg: auth(apple_id=''), fetch_assets=fetch)
)PY");
        QVERIFY(!mock.isEmpty());

        const auto seed = [](const QString &data, const QString &) { return seedThumbPhotos(data, {"hero-0"}); };

        QVERIFY(ui.init("hero-arrival-race", "en", false, seed, mock, true));
        QTRY_VERIFY(named(ui.root, "monthsList") && named(ui.root, "monthsList")->isVisible());
        QTRY_VERIFY(named(ui.root, "monthCard_2026_12") != nullptr);
        QQuickItem *card = named(ui.root, "monthCard_2026_12");
        QQuickItem *heroImg = findItem(card, [](QQuickItem *item) {
            return item->inherits("QQuickImage")
                && item->property("source").toUrl().toString().startsWith(QLatin1String("image://chitra/thumb/"));
        });
        QVERIFY(heroImg);
        QTRY_COMPARE(heroImg->property("status").toInt(), 2); // Image.Loading
        QTRY_VERIFY(QFile::exists(raceAsked));

        QSignalSpy heroSourceSpy(heroImg, SIGNAL(sourceChanged(QUrl)));
        QVERIFY(heroSourceSpy.isValid());
        bool sawArrivalWhileLoading = false;
        connect(ui.backend.get(), &chitra::Backend::assetThumbReady, heroImg, [&](const QString &key) {
            if (key != QLatin1String("icloud|hero-0"))
                return;
            // PreviewPreparation emits a second assetThumbReady asynchronously once it writes
            // the preview (#749); assert the Loading-to-Error invariant on the first arrival
            // and verify any subsequent preview arrival never triggers a second reload.
            if (!sawArrivalWhileLoading) {
                QCOMPARE(heroImg->property("status").toInt(), 2);
                QCOMPARE(heroSourceSpy.count(), 0);
                sawArrivalWhileLoading = true;
            } else {
                QVERIFY(heroSourceSpy.count() <= 1);
            }
        });

        QVERIFY(writeFile(failRace, "fail"));
        QTRY_COMPARE(heroImg->property("status").toInt(), 1); // Image.Ready
        QVERIFY(sawArrivalWhileLoading);
        QCOMPARE(heroSourceSpy.count(), 1);

        // Verify the rendered month hero area actually painted the delivered green pixels.
        QTRY_VERIFY([&] {
            const QImage frame = grabScene(ui.window);
            const QPointF pt = heroImg->mapToScene(QPointF(heroImg->width() / 2, heroImg->height() * 0.25));
            const QPoint px = (pt * frame.devicePixelRatio()).toPoint();
            return frame.rect().contains(px) && isGreenPixel(frame.pixelColor(px));
        }());

        ui.warnings.removeIf([](const QString &w) { return w.contains("injected-hero-race-error"); });
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #375: a scrolled dense-grid zoom step binds visible tiles once (not twice across
    // setColumns + positionViewAtIndex), holds retained pixels across the reassignment without
    // flashing blank, keeps tile delegates slim (no per-tile DragHandler/MouseArea/Timer/Behavior),
    // and flushes deferred off-screen cacheBuffer rows immediately when scrolling resumes.
    void scrolledDenseZoomRebindsOnceAndKeepsTilesSlim() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("dense-zoom-rebind", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        auto *gridList = named(ui.root, "gridList");
        QVERIFY(gridArea && gridList);
        gridArea->setProperty("coverSupported", false); // with a GPU, columns would change a frame later

        ui.backend->setGridGranularity("all");
        QTRY_VERIFY(ui.backend->rowModel()->denseMode());
        // Zoom out to near-densest columns so many rows are live and scrolled positioning jumps far.
        const int maxCols = gridArea->property("maxColumns").toInt();
        const int minCols = gridArea->property("minColumns").toInt();
        const int autoCols = gridArea->property("autoColumns").toInt();
        const int startCols = ui.backend->steppedGridColumns(maxCols, +1, minCols, maxCols, autoCols);
        QVERIFY(startCols >= 10 && maxCols > startCols);
        const double usable = gridArea->property("usableWidth").toDouble();
        const double screenW = ui.window->screen() ? ui.window->screen()->size().width() : 1920.0;
        ui.backend->setAllTileZoom(ui.backend->zoomForGridColumns(true, startCols, usable, screenW, ui.window->devicePixelRatio()));
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), startCols);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        // Scroll well into the middle of the library so zooming jumps rows rather than staying at row 0.
        const int rows = ui.backend->rowModel()->rowCount();
        QVERIFY(rows > 30);
        QMetaObject::invokeMethod(gridList, "positionViewAtIndex", Q_ARG(int, rows / 2), Q_ARG(int, 1));
        QTRY_VERIFY(!gridList->property("atYBeginning").toBool());

        QList<QPointer<QQuickItem>> before;
        collectNamed(gridList, "tileThumbnail", before);
        QVERIFY(before.size() >= startCols * 3);
        QTRY_VERIFY(std::all_of(before.cbegin(), before.cend(), [](const QPointer<QQuickItem> &img) {
            return !img || !img->isVisible() || img->property("status").toInt() == 1;
        }));

        // Verify per-tile delegate stays slim: no per-tile DragHandler, MouseArea, Timer, or Behavior.
        int perTileDrag = 0, perTileMouse = 0, perTileTimer = 0, perTileBehavior = 0;
        for (const QPointer<QQuickItem> &img : std::as_const(before)) {
            if (!img || !img->parentItem())
                continue;
            QQuickItem *tile = img->parentItem();
            std::function<void(QObject *)> scan = [&](QObject *obj) {
                if (obj->inherits("QQuickDragHandler")) ++perTileDrag;
                if (obj->inherits("QQuickMouseArea") && obj->objectName() != QLatin1String("tileSelectTick")) ++perTileMouse;
                if (obj->inherits("QQmlTimer")) ++perTileTimer;
                if (obj->inherits("QQuickBehavior")) ++perTileBehavior;
                for (QObject *child : obj->children())
                    scan(child);
            };
            scan(tile);
        }
        QCOMPARE(perTileDrag, 0);
        QCOMPARE(perTileMouse, 0);
        QCOMPARE(perTileTimer, 0);
        QCOMPARE(perTileBehavior, 0);

        // Watch visible tiles across a scrolled zoom-out step to the densest rung.
        const auto onScreen = [gridList](QQuickItem *img) {
            const qreal y = img->mapToItem(gridList, QPointF(0, 0)).y();
            return img->isVisible() && y >= 0 && y + img->height() <= gridList->height();
        };
        std::vector<std::pair<QPointer<QQuickItem>, std::unique_ptr<QSignalSpy>>> spies;
        QSet<QQuickItem *> blanked;
        QObject guard;
        for (const QPointer<QQuickItem> &img : std::as_const(before)) {
            if (!img || !onScreen(img))
                continue;
            auto spy = std::make_unique<QSignalSpy>(img.data(), SIGNAL(sourceChanged(QUrl)));
            QVERIFY(spy->isValid());
            spies.emplace_back(img, std::move(spy));
            connect(img.data(), &QQuickItem::opacityChanged, &guard, [&blanked, item = img.data()] {
                // Ignore the 180 ms slow-load grace timeout (delayedLoad == true), which can fire
                // under ASan when 170+ uncached decodes run across a quantized bucket switch (#358);
                // broken holdOnKeyChange / reflow blanking drops opacity immediately with delayedLoad == false.
                if (item->opacity() < 1.0 && !item->property("delayedLoad").toBool())
                    blanked.insert(item);
            });
        }
        QVERIFY(int(spies.size()) >= startCols);

        pressChar(ui.window, '-');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), maxCols);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        // No tile that stayed on screen with a photo may have double-bound or flashed blank,
        // and visible tiles must actually rebind to their new column layout (not stay stale).
        int rebound = 0;
        int doubleBound = 0;
        int blankedOnScreen = 0;
        for (const auto &[img, spy] : spies) {
            if (!img || !onScreen(img) || img->property("contentKey").toString().isEmpty())
                continue;
            if (spy->count() >= 1)
                ++rebound;
            if (spy->count() > 1)
                ++doubleBound;
            if (blanked.contains(img.data()))
                ++blankedOnScreen;
        }
        QVERIFY2(rebound >= startCols, qPrintable(QString("only %1 watched tiles rebound").arg(rebound)));
        QCOMPARE(doubleBound, 0);
        if (QLibraryInfo::version() >= QVersionNumber(6, 8))
            QCOMPARE(blankedOnScreen, 0);

        // Zoom back in synchronously (without pumping events for the 40 ms timer), verify
        // off-screen cacheBuffer rows are deferred, and verify writing contentY clears the
        // deferred flag synchronously.
        QMetaObject::invokeMethod(gridArea, "stepZoom",
                                  Q_ARG(QVariant, 1), Q_ARG(QVariant, -1),
                                  Q_ARG(QVariant, -1), Q_ARG(QVariant, false));
        QCOMPARE(gridArea->property("computedColumns").toInt(), startCols);
        QVERIFY(gridArea->property("hasDeferredOffscreenRows").toBool());
        gridList->setProperty("contentY", gridList->property("contentY").toReal() + 180.0);
        QVERIFY(!gridArea->property("hasDeferredOffscreenRows").toBool());
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        // Verify visible tiles match the model's actual asset identity for their row/column,
        // alongside rendered pixels.
        auto *model = ui.backend->rowModel();
        QQuickItem *checkedThumb = nullptr;
        int matchedTiles = 0;
        for (QQuickItem *rowItem : gridList->property("contentItem").value<QQuickItem *>()->childItems()) {
            if (!rowItem || !rowItem->isVisible() || !rowItem->property("isHeader").isValid()
                    || rowItem->property("isHeader").toBool())
                continue;
            const qreal ry = rowItem->y() - gridList->property("contentY").toReal();
            if (ry < 0 || ry + rowItem->height() > gridList->height())
                continue;
            int rowIdx = -1;
            QMetaObject::invokeMethod(gridList, "indexAt", Q_RETURN_ARG(int, rowIdx),
                                      Q_ARG(qreal, 16.0), Q_ARG(qreal, rowItem->y() + rowItem->height() * 0.5));
            QVERIFY(rowIdx >= 0);
            QList<QPointer<QQuickItem>> rowThumbs;
            collectNamed(rowItem, "tileThumbnail", rowThumbs);
            for (const QPointer<QQuickItem> &img : std::as_const(rowThumbs)) {
                if (!img || !img->parentItem() || !img->parentItem()->isVisible())
                    continue;
                QQuickItem *tile = img->parentItem();
                const int col = tile->property("index").toInt();
                const int expectedFlat = model->assetIndexAt(rowIdx, col);
                QCOMPARE(tile->property("flatIdx").toInt(), expectedFlat);
                QCOMPARE(tile->property("compositeKey").toString(), model->compositeKeyAt(expectedFlat));
                ++matchedTiles;
                if (!checkedThumb)
                    checkedThumb = img.data();
            }
        }
        QVERIFY(matchedTiles >= startCols);
        QVERIFY(checkedThumb);
        QTRY_COMPARE(checkedThumb->property("status").toInt(), 1);
        QTRY_COMPARE(checkedThumb->opacity(), 1.0);
        ui.verifyTileRenderedColor(checkedThumb->property("contentKey").toString(), isGreenPixel,
                                   "scrolled dense tile renders green after zoom and immediate scroll");

        // Pressing on one tile and releasing over a neighbour must not toggle the neighbour (#375).
        {
            QQuickItem *row0 = nullptr;
            for (QQuickItem *rowItem : gridList->property("contentItem").value<QQuickItem *>()->childItems()) {
                if (!rowItem || !rowItem->isVisible() || !rowItem->property("isHeader").isValid()
                        || rowItem->property("isHeader").toBool())
                    continue;
                const qreal ry = rowItem->y() - gridList->property("contentY").toReal();
                if (ry >= 0 && ry + rowItem->height() <= gridList->height()) {
                    row0 = rowItem;
                    break;
                }
            }
            QVERIFY(row0);
            QList<QPointer<QQuickItem>> thumbs;
            collectNamed(row0, "tileThumbnail", thumbs);
            QQuickItem *t0 = nullptr;
            QQuickItem *t1 = nullptr;
            for (const auto &img : std::as_const(thumbs)) {
                if (!img || !img->parentItem() || !img->parentItem()->isVisible())
                    continue;
                if (img->parentItem()->property("index").toInt() == 0) t0 = img->parentItem();
                if (img->parentItem()->property("index").toInt() == 1) t1 = img->parentItem();
            }
            QVERIFY(t0 && t1);
            const QPoint p0 = t0->mapToScene(QPointF(t0->width() - 2, t0->height() * 0.5)).toPoint();
            const QPoint p1 = t1->mapToScene(QPointF(2, t1->height() * 0.5)).toPoint();
            QTest::mousePress(ui.window, Qt::LeftButton, Qt::ControlModifier, p0);
            QTest::mouseMove(ui.window, p1);
            QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::ControlModifier, p1);
            QCOMPARE(ui.backend->selectedCount(), 0);

            // Rapid clicks across a tile boundary (within the double-click interval) must
            // select/focus the second tile instead of being swallowed or opening the viewer (#375).
            const int flat0 = t0->property("flatIdx").toInt();
            const int flat1 = t1->property("flatIdx").toInt();
            QTest::mouseClick(ui.window, Qt::LeftButton, Qt::ControlModifier, p0);
            QTest::lastMouseTimestamp -= QTest::mouseDoubleClickInterval;
            QTest::mouseClick(ui.window, Qt::LeftButton, Qt::ControlModifier, p1);
            QVERIFY(!ui.backend->viewerOpen());
            QCOMPARE(ui.backend->focusedIndex(), flat1);
            QVERIFY(ui.backend->isSelected(flat0));
            QVERIFY(ui.backend->isSelected(flat1));
            ui.backend->clearSelection();

            // Grid motion between mouse press and drag activation must still drag the tile
            // that received the press, not whatever moved under pressPosition (#375).
            QString draggedFile;
            ui.backend->setDragLauncher([&](const QList<QUrl> &urls, const QImage &) {
                if (!urls.isEmpty())
                    draggedFile = urls.first().fileName();
            });
            const QString key0 = t0->property("compositeKey").toString();
            const int targetIdx = t0->property("flatIdx").toInt();
            const QString expectedFile = model->assetAt(targetIdx).value("filename").toString();
            QImage dispImg(32, 32, QImage::Format_RGB32);
            dispImg.fill(QColor("#208050"));
            QByteArray dispPng;
            QBuffer dispBuf(&dispPng);
            QVERIFY(dispBuf.open(QIODevice::WriteOnly) && dispImg.save(&dispBuf, "PNG"));
            QVERIFY(!ui.backend->cacheManager()->storeBytes(key0, chitra::CacheTier::Display, "png", dispPng).isEmpty());
            const QPoint pressPt = t0->mapToScene(QPointF(t0->width() * 0.5, t0->height() * 0.5)).toPoint();
            QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, pressPt);
            gridList->setProperty("contentY", gridList->property("contentY").toReal() + t0->height() * 2.0);
            QTest::mouseMove(ui.window, pressPt + QPoint(35, 25));
            QTest::mouseMove(ui.window, pressPt + QPoint(70, 50));
            // Wait for off-thread staging to launch the drag before releasing, so slow ASan runs
            // do not cancel the gesture before the launcher callback runs.
            QTRY_COMPARE(draggedFile, expectedFile);
            QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, pressPt + QPoint(70, 50));
        }

        // Column change while hidden in Months must resynchronize tiles on return (#375).
        {
            ui.backend->setGridGranularity("months");
            QTRY_VERIFY(!gridList->isVisible());
            ui.backend->setAllTileZoom(1.0);
            ui.backend->setGridGranularity("all");
            QTRY_VERIFY(gridList->isVisible());
            QTRY_COMPARE(gridArea->property("computedColumns").toInt(), autoCols);
            int synced = 0;
            for (QQuickItem *rowItem : gridList->property("contentItem").value<QQuickItem *>()->childItems()) {
                if (!rowItem || !rowItem->isVisible() || !rowItem->property("isHeader").isValid()
                        || rowItem->property("isHeader").toBool())
                    continue;
                int rowIdx = -1;
                QMetaObject::invokeMethod(gridList, "indexAt", Q_RETURN_ARG(int, rowIdx),
                                          Q_ARG(qreal, 16.0), Q_ARG(qreal, rowItem->y() + rowItem->height() * 0.5));
                if (rowIdx < 0)
                    continue;
                QList<QPointer<QQuickItem>> rowThumbs;
                collectNamed(rowItem, "tileThumbnail", rowThumbs);
                for (const QPointer<QQuickItem> &img : std::as_const(rowThumbs)) {
                    if (!img || !img->parentItem() || !img->parentItem()->isVisible())
                        continue;
                    QQuickItem *tile = img->parentItem();
                    const int col = tile->property("index").toInt();
                    const int expectedFlat = model->assetIndexAt(rowIdx, col);
                    QCOMPARE(tile->property("flatIdx").toInt(), expectedFlat);
                    ++synced;
                }
            }
            QVERIFY(synced >= autoCols);
        }

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void compressedViewsScaleAcrossMonitors() {
        UiHarness ui;
        QVERIFY(ui.init("compressed-scale", "en", false, seedManyYearsCatalog));
        QTRY_VERIFY(ui.backend->totalCount() > 50);
        ui.backend->setGridGranularity("years");
        QQuickItem *cards = nullptr;
        QTRY_VERIFY((cards = named(ui.root, "yearsList")) && cards->isVisible());
        auto *compressed = cards->parentItem();
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(compressed && gridArea);

        // 1500x900 keeps 2 year columns.
        ui.window->resize(1500, 900);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(1500, 900));
        settle(ui.window);
        QTRY_COMPARE(compressed->property("yearColumns").toInt(), 2);
        auto *count1500 = named(cards, "yearCardCount");
        QVERIFY(count1500);
        const int baseYearCountPx = count1500->property("font").value<QFont>().pixelSize();

        // Scroll to a middle year on an overflowing 67-year list, widen to 2560x1440 (3 columns,
        // still overflowing by >400 px), and verify repacking preserves the visible top year.
        QMetaObject::invokeMethod(compressed, "scrollToYear", Q_ARG(QVariant, 1995));
        settle(ui.window);
        QTRY_VERIFY(cards->property("contentY").toReal() > 0.0);
        QTRY_COMPARE(gridArea->property("activeYear").toInt(), 1995);
        QTRY_VERIFY(named(cards, "yearCard_1995") && inViewport(named(cards, "yearCard_1995"), cards));
        ui.window->resize(2560, 1440);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(2560, 1440));
        settle(ui.window);
        QTRY_COMPARE(compressed->property("yearColumns").toInt(), 3);
        QVERIFY2(compressed->property("yearCardHeight").toInt() > 280,
                 qPrintable(QString::number(compressed->property("yearCardHeight").toInt())));
        QVERIFY2(cards->property("contentHeight").toReal() > cards->height() + 400.0,
                 qPrintable(QStringLiteral("contentHeight=%1 height=%2")
                                .arg(cards->property("contentHeight").toReal()).arg(cards->height())));
        QTRY_VERIFY(cards->property("contentY").toReal() > 0.0);
        QTRY_COMPARE(gridArea->property("activeYear").toInt(), 1995);
        auto *card1995 = named(cards, "yearCard_1995");
        QTRY_VERIFY(card1995 && inViewport(card1995, cards));
        auto *count2560 = named(card1995, "yearCardCount");
        QVERIFY(count2560);
        QVERIFY(count2560->property("font").value<QFont>().pixelSize() > baseYearCountPx);

        // Narrow 720x480 window with Info drawer open forces narrow year card (< 320 px):
        // hides sparkline and elides both footer labels cleanly without overlap or overflow.
        QMetaObject::invokeMethod(compressed, "scrollToYear", Q_ARG(QVariant, 2026));
        settle(ui.window);
        ui.backend->info()->setOpen(true);
        ui.window->resize(720, 480);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        settle(ui.window);
        QTRY_COMPARE(compressed->property("yearColumns").toInt(), 1);
        auto *card = named(cards, "yearCard_2026");
        QTRY_VERIFY(card && inViewport(card, cards));
        QVERIFY2(card->width() < 320.0, qPrintable(QString::number(card->width())));
        const QRectF cardRect = sceneRect(card);
        QList<QQuickItem *> footerLabels;
        std::function<void(QQuickItem *)> collect = [&](QQuickItem *item) {
            for (auto *child : item->childItems()) {
                if (child->isVisible() && child->property("text").isValid() && !child->property("text").toString().isEmpty()
                        && sceneRect(child).top() >= cardRect.bottom() - 36.0)
                    footerLabels.append(child);
                collect(child);
            }
        };
        collect(card);
        QCOMPARE(footerLabels.size(), 2);
        std::sort(footerLabels.begin(), footerLabels.end(), [](QQuickItem *a, QQuickItem *b) {
            return sceneRect(a).left() < sceneRect(b).left();
        });
        for (QQuickItem *lbl : std::as_const(footerLabels)) {
            QVERIFY2(cardRect.adjusted(-0.5, -0.5, 0.5, 0.5).contains(sceneRect(lbl)),
                     qPrintable(lbl->property("text").toString()));
            QVERIFY2(lbl->property("paintedWidth").toReal() <= lbl->width() + 0.5,
                     qPrintable(QStringLiteral("%1 painted=%2 > width=%3")
                                    .arg(lbl->property("text").toString())
                                    .arg(lbl->property("paintedWidth").toReal()).arg(lbl->width())));
        }
        QVERIFY(sceneRect(footerLabels[0]).right() <= sceneRect(footerLabels[1]).left() + 0.5);

        // Months drops to 1 column when ultra-narrow (< 360 px) and scales up on 2560x1440.
        ui.backend->setGridGranularity("months");
        QTRY_VERIFY(named(ui.root, "monthsList") && named(ui.root, "monthsList")->isVisible());
        settle(ui.window);
        QTRY_COMPARE(compressed->property("monthColumns").toInt(), 1);
        ui.backend->info()->setOpen(false);
        ui.window->resize(2560, 1440);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(2560, 1440));
        settle(ui.window);
        QVERIFY(compressed->property("monthColumns").toInt() >= 6);
        QVERIFY(compressed->property("monthCardHeight").toInt() <= 300);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS_IN_PARTS(GridUiTests, 2)

#include "ui_tests_grid.moc"
