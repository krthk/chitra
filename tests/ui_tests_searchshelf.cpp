// Click-through UI tests: the shelf under the search field and the date picker (#697). Run with
// `chitra_ui_tests SearchShelfUiTests [testFunction...]`.
#include "ui_test_support.h"
#include "recordprobe.h"
#include "searchcontroller.h"
#include "searchsuggestions.h"
#include "townnames.h"

#include <QClipboard>
#include <QFontMetricsF>
#include <QSignalSpy>
#include <QStyleHints>
#include <QWindow>

namespace {

// seedPeopleCatalog (six photos on the 15th of every month from 2018 to 2026, with John Adams, Thomas
// Jefferson and George Washington among twenty people), with places: three photos in Tokyo in March 2019 and
// two in Ottawa in May 2020.
bool seedShelfCatalog(const QString &dataDir, const QString &rootDir) {
    return seedPeopleCatalog(dataDir, rootDir)
        && execCatalog(dataDir, "UPDATE assets SET latitude = 35.68, longitude = 139.69 WHERE asset_id IN ('2019-03-0', '2019-03-1', '2019-03-2');"
                                "UPDATE assets SET latitude = 45.42, longitude = -75.7 WHERE asset_id IN ('2020-05-0', '2020-05-1');");
}

// Adams is in five photos, Jefferson in three (two of them with Adams), Washington in one.
void seedFaces(SearchWorker &worker) {
    worker.faces("p-adams", {"2019-03-0", "2019-03-1", "2020-05-0", "2025-12-0", "2026-01-0"});
    worker.faces("p-jefferson", {"2019-03-0", "2019-03-1", "2021-07-0"});
    worker.faces("p-washington", {"2022-02-0"});
}

} // namespace

class SearchShelfUiTests : public UiTestBase {
    Q_OBJECT

    chitra::SearchSuggestions *suggestions(UiHarness &ui) { return ui.backend->search()->suggestions(); }

    // The field has the keyboard, and the shelf its first lists.
    QQuickItem *openShelf(UiHarness &ui) {
        pressChar(ui.window, '/');
        QQuickItem *shelf = nullptr;
        [&] {
            QTRY_VERIFY_WITH_TIMEOUT((shelf = named(ui.root, "searchShelf")), kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(shelf->property("shown").toBool() && suggestions(ui)->isReady(), kWorkerMs);
            // Places with the first lists, not after them (#710).
            QVERIFY(!suggestions(ui)->property("places").toList().isEmpty());
            settle(ui.window);
        }();
        return QTest::currentTestFailed() ? nullptr : shelf;
    }

    // The count of a shelf opened again after a change, for a shelf that stays on screen: as when the user goes on
    // in the shelf before that count is there (#738).
    void countAgain(UiHarness &ui) {
        suggestions(ui)->setActive(false);
        suggestions(ui)->setActive(true);
    }

    // Ready: the lists are those of the chips in the field now.
    void waitForLists(UiHarness &ui) {
        QTRY_VERIFY_WITH_TIMEOUT(suggestions(ui)->isReady(), kWorkerMs);
        settle(ui.window);
    }

    // The tiles from the first to the last, as "kind:label".
    static QStringList tilesShown(UiHarness &ui) {
        QList<QQuickItem *> tiles;
        auto *shelf = named(ui.root, "searchShelfTiles");
        std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
            if (item->objectName().startsWith("searchShelfTile_") && item->isVisible())
                tiles << item;
            for (QQuickItem *child : item->childItems())
                walk(child);
        };
        walk(shelf);
        std::sort(tiles.begin(), tiles.end(), [](QQuickItem *a, QQuickItem *b) { return a->mapToScene(QPointF()).x() < b->mapToScene(QPointF()).x(); });
        QStringList out;
        for (QQuickItem *tile : std::as_const(tiles))
            out << tile->objectName().section('_', 1, 1);
        return out;
    }

    static QStringList shownIds(UiHarness &ui) {
        QStringList out;
        for (int i = 0; i < ui.backend->rowModel()->totalAssets(); ++i)
            out << ui.backend->rowModel()->compositeKeyAt(i).section('|', 1);
        std::sort(out.begin(), out.end());
        return out;
    }

    static QString chipsOf(UiHarness &ui) {
        QStringList out;
        for (const QVariant &chip : ui.backend->search()->chips())
            out << chip.toMap().value("kind").toString() + ":" + chip.toMap().value("label").toString();
        return out.join(", ");
    }

    // The color drawn at the middle of an item.
    static QString colorAt(UiHarness &ui, QQuickItem *item) {
        ui.window->update();
        const QImage frame = grabScene(ui.window);
        const QPoint px = (item->mapToScene(QPointF(item->width() / 2, item->height() / 2)) * frame.devicePixelRatio()).toPoint();
        return frame.rect().contains(px) ? frame.pixelColor(px).name() : QString();
    }

    static QString accessibleName(QQuickItem *item) {
        QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(item);
        return iface ? iface->text(QAccessible::Name) : QString();
    }

    // A pick by mouse leaves the shelf deaf to clicks for a double-click's time: the next click is another one.
    static void waitForClicks(UiHarness &ui) {
        QTRY_VERIFY(!named(ui.root, "searchShelf")->property("clicksPaused").toBool());
    }

    // The year labels drawn under the date picker's timeline.
    static QList<QQuickItem *> timelineYears(UiHarness &ui) {
        QList<QQuickItem *> out;
        std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
            if (item->isVisible() && item->property("text").toString().size() == 4 && item->inherits("QQuickText"))
                out << item;
            for (QQuickItem *child : item->childItems())
                walk(child);
        };
        walk(named(ui.root, "searchDatesTimeline"));
        return out;
    }

private slots:
    // A month's picture in the date picker is cropped around its photo's point.
    void datePicturesCropAroundTheirFocus() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-focus", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        click(ui.window, named(ui.root, "searchShelfTile_dates_0"));
        auto *pictures = named(ui.root, "searchDatesPictures");
        QVERIFY(pictures);
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20261201")); // its own months are in
        const QString url = bandedPicture(ui.dir.filePath("wide.png"), QSize(400, 100));
        QVERIFY(!url.isEmpty());
        QVariantMap month = suggestions(ui)->property("months").toList().last().toMap();
        const QString cellName = QStringLiteral("searchDatesPicture_%1").arg(month.value("firstDay").toInt());
        for (const bool focused : {false, true}) {
            month.insert("cover", url);
            if (focused)
                month.insert("focusX", 0.95);
            QVERIFY(shelf->setProperty("monthsModel", QVariantList{month}));
            const auto rightEdge = [&] {
                auto *cell = named(pictures, cellName);
                return rightEdgeOf(ui.window, cell ? named(cell, "cover") : nullptr);
            };
            QTRY_COMPARE(rightEdge(), QString(focused ? "#2040d0" : "#d02040"));
        }
        // The fixture has a face picture that isn't there; nothing else may complain.
        QCOMPARE(ui.warnings.filter(QStringLiteral("Unable to assign")), QStringList());
        QCOMPARE(ui.warnings.filter(QStringLiteral("Error:")), QStringList());
    }

    // A place's tile shows its best photo around the faces that the index found in it (#843).
    void aPlacesTileCropsAroundTheFaces() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-faces", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedShelfCatalog(dataDir, rootDir) && giveWideThumbnail(dataDir, rootDir, "2019-03-1");
        }));
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        // Ahead of the favorite, which other tests show too: Qt would still have its picture from one of those.
        worker.look("2019-03-1", 1000, 0, 95, 50);
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QVERIFY(openShelf(ui));
        QQuickItem *japan = nullptr;
        for (int i = 0; !japan && named(ui.root, QStringLiteral("searchShelfTile_place_%1").arg(i)); ++i) {
            auto *tile = named(ui.root, QStringLiteral("searchShelfTile_place_%1").arg(i));
            if (accessibleName(tile).startsWith("Japan"))
                japan = tile;
        }
        QVERIFY(japan);
        QTRY_COMPARE_WITH_TIMEOUT(rightEdgeOf(ui.window, named(japan, "picture")), QString("#2040d0"), kWorkerMs);
    }

    // Focusing the field opens the shelf under the bar; the photos move down by its height and nothing covers
    // them. One Esc closes it and hands the keyboard to the photos; so does a click into them.
    void shelfOpensUnderTheBarAndMovesThePhotos() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-open", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(!named(ui.root, "searchShelfLoader")->property("active").toBool()); // nothing until the field is used
        QVERIFY(!ui.backend->search()->findChild<chitra::SearchSuggestions *>());
        auto *area = named(ui.root, "gridArea");
        auto *bar = named(ui.root, "gridBar");
        settle(ui.window);
        const qreal top = sceneRect(area).top();
        const QRectF rail = sceneRect(named(ui.root, "scrubberRail"));

        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        QVERIFY(ui.backend->search()->findChild<chitra::SearchSuggestions *>()); // made now
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        const QRectF shelfRect = sceneRect(shelf);
        QCOMPARE(shelfRect.height(), 128.0);
        QCOMPARE(shelfRect.top(), sceneRect(bar).bottom());
        QCOMPARE(sceneRect(area).top(), shelfRect.bottom()); // right under it, not under it
        QCOMPARE(sceneRect(area).top(), top + shelfRect.height());
        QVERIFY(named(ui.root, "scrubberRail")->isVisible());
        QCOMPARE(sceneRect(named(ui.root, "scrubberRail")).top(), rail.top() + shelfRect.height());
        // Who is in most photos comes first; the pet is never there.
        QCOMPARE(tilesShown(ui).first(), QString("person"));
        QVERIFY(tilesShown(ui).contains("place") && tilesShown(ui).contains("year"));
        QCOMPARE(tilesShown(ui).last(), QString("dates"));
        QCOMPARE(accessibleName(named(ui.root, "searchShelfTile_person_0")), QString("John Adams, 5 photos"));
        // Japan shows a photo of Japan: the fixture's March 2019 is red, every other month green.
        QQuickItem *japan = nullptr;
        for (int i = 0; !japan && named(ui.root, QStringLiteral("searchShelfTile_place_%1").arg(i)); ++i) {
            auto *tile = named(ui.root, QStringLiteral("searchShelfTile_place_%1").arg(i));
            if (accessibleName(tile).startsWith("Japan"))
                japan = tile;
        }
        QVERIFY(japan);
        QTRY_COMPARE_WITH_TIMEOUT(named(japan, "picture")->property("status").toInt(), 1, kWorkerMs); // Image.Ready
        QTRY_COMPARE_WITH_TIMEOUT(colorAt(ui, named(japan, "picture")), QString("#d02040"), kWorkerMs);

        // Typing narrows the tiles and moves nothing.
        typeText(ui.window, "tho");
        settle(ui.window);
        QCOMPARE(sceneRect(area).top(), shelfRect.bottom());
        QCOMPARE(tilesShown(ui), (QStringList{"person", "dates"}));
        QCOMPARE(accessibleName(named(ui.root, "searchShelfTile_person_0")), QString("Thomas Jefferson, 3 photos"));

        // One Esc closes it, and the keyboard is the photos' again: a letter is a shortcut.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        settle(ui.window);
        QCOMPARE(sceneRect(area).top(), top);
        QVERIFY(!named(ui.root, "searchInput")->hasActiveFocus());
        QVERIFY(ui.hasVisibleLibraryFocus());
        QVERIFY(named(ui.root, "searchInput")->property("text").toString().isEmpty());
        QVERIFY(!suggestions(ui)->isActive()); // nothing is counted for a shelf that isn't there
        const bool sidebar = ui.window->property("sidebarOpen").toBool();
        pressChar(ui.window, 's');
        QCOMPARE(ui.window->property("sidebarOpen").toBool(), !sidebar);
        pressChar(ui.window, 's');
        QVERIFY(named(ui.root, "searchInput")->property("text").toString().isEmpty());

        // A click into the photos closes it, once a second click of a double-click can't come any more.
        QVERIFY(openShelf(ui));
        click(ui.window, ui.visibleTile("icloud|2026-12-3"));
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        settle(ui.window);
        QCOMPARE(sceneRect(area).top(), top);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A person's tile adds the chip and shows exactly their photos; the field keeps the keyboard and the shelf
    // stays, now with those in photos with them, each with the chosen face. "and" joins two people.
    void pickingAPersonShowsTheirPhotosAndWhoIsWithThem() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-person", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        click(ui.window, named(ui.root, "searchShelfTile_person_0"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1", "2020-05-0", "2025-12-0", "2026-01-0"}), kWorkerMs);
        QCOMPARE(chipsOf(ui), QString("person:John Adams"));
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus()); // the next pick is the user's
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());

        waitForLists(ui);
        auto *jefferson = named(ui.root, "searchShelfTile_person_0");
        QCOMPARE(accessibleName(jefferson), QString("Thomas Jefferson, in 2 photos with John Adams"));
        QVERIFY(!named(ui.root, "searchShelfTile_person_1")); // Washington is in none of them
        QTRY_VERIFY(named(jefferson, "togetherFace")->isVisible());
        ui.snapshot("together");

        // Esc while a pick is on its way closes the shelf and keeps the pick; its answer leaves the keyboard alone.
        worker.holdIndex(true);
        waitForClicks(ui);
        click(ui.window, jefferson);
        QVERIFY(ui.backend->search()->isRunning());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        QVERIFY(ui.backend->search()->isRunning());
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, person:Thomas Jefferson"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1"}), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        settle(ui.window);
        QVERIFY(ui.hasVisibleLibraryFocus());
        QTRY_VERIFY(named(ui.root, "searchChip1"));
        auto *join = named(ui.root, "searchChipJoin1");
        QVERIFY(join && join->isVisible());
        QCOMPARE(join->property("text").toString(), QString("and"));
        QVERIFY(!named(ui.root, "searchChipJoin0")->isVisible());
        QCOMPARE(accessibleName(named(ui.root, "searchChip1")), QString("and Person: Thomas Jefferson"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A word typed and found by a tile becomes its chip; "or" joins two places, nothing joins chips of other kinds.
    void typedWordsNarrowTheTilesAndChipsSayHowTheyCombine() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-places", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "ja");
        QTRY_COMPARE(tilesShown(ui), (QStringList{"place", "dates"}));
        click(ui.window, named(ui.root, "searchShelfTile_place_0"));
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1", "2019-03-2"}), kWorkerMs);
        QCOMPARE(chipsOf(ui), QString("place:Japan"));
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString()); // the word is the chip now

        typeText(ui.window, "canada 2020");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("place:Japan, place:Canada, date:2020"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2020-05-0", "2020-05-1"}), kWorkerMs);
        QVERIFY(!named(ui.root, "searchShelfLoader")->isVisible()); // Enter closes it
        QTRY_VERIFY(named(ui.root, "searchChip2"));
        QCOMPARE(named(ui.root, "searchChipJoin1")->property("text").toString(), QString("or"));
        QVERIFY(named(ui.root, "searchChipJoin1")->isVisible());
        QVERIFY(!named(ui.root, "searchChipJoin2")->isVisible());
        QCOMPARE(accessibleName(named(ui.root, "searchChip1")), QString("or Place: Canada"));
        QCOMPARE(accessibleName(named(ui.root, "searchChip2")), QString("Date: 2020"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #744: the towns photos are named after come up as the user types, not at rest; a town's tile finds exactly its
    // photos.
    void typingBringsUpTheTownsOfPhotos() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-towns", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        chitra::TownNames *towns = ui.backend->townNames();
        QSignalSpy wereNamed(towns, &chitra::TownNames::changed);
        towns->setDelay(0);
        towns->consider();
        QTRY_VERIFY_WITH_TIMEOUT(wereNamed.count() == 1 && towns->isIdle(), kWorkerMs);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        const auto labels = [](const QVariant &list) {
            QStringList out;
            for (const QVariant &place : list.toList())
                out << place.toMap().value("label").toString();
            std::sort(out.begin(), out.end());
            return out.join(", ");
        };
        QCOMPARE(labels(shelf->property("placeItems")), QString("Canada, Japan")); // at rest
        const int counts = suggestions(ui)->countsBegun();
        QCOMPARE(labels(suggestions(ui)->property("towns")), QString()); // and not counted
        typeText(ui.window, "TOK");
        // Counted now, without case; with its country, as the state of Tokyo has its name.
        // After it, towns that only have them around them (#894), one of them after a hyphen.
        QTRY_COMPARE(labels(suggestions(ui)->property("towns")), QString("Near Nishi-Tokyo-shi, Near Tokorozawa, Tokyo, Japan"));
        QCOMPARE(suggestions(ui)->countsBegun(), counts); // but not the rest again
        QTRY_COMPARE(labels(shelf->property("placeItems")), QString("Near Nishi-Tokyo-shi, Near Tokorozawa, Tokyo, Japan"));
        QVERIFY2(accessibleName(named(ui.root, "searchShelfTile_place_0")).startsWith("Tokyo, Japan"),
                 qPrintable(accessibleName(named(ui.root, "searchShelfTile_place_0"))));
        for (int i = 0; i < 3; ++i)
            QTest::keyClick(ui.window, Qt::Key_Backspace);
        QTRY_COMPARE(labels(suggestions(ui)->property("towns")), QString());
        typeText(ui.window, "ott,"); // as the tiles read it: no town's, nor a place's
        QTRY_COMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("ott,"));
        settle(ui.window);
        QCOMPARE(labels(shelf->property("placeItems")), QString());
        QTest::keyClick(ui.window, Qt::Key_Backspace);
        QTRY_COMPARE(labels(shelf->property("placeItems")), QString("Near Ottawa South, Ottawa"));
        QTRY_COMPARE(tilesShown(ui), (QStringList{"place", "place", "dates"}));
        QVERIFY2(accessibleName(named(ui.root, "searchShelfTile_place_0")).startsWith("Ottawa"), "the town photos are named after first");
        click(ui.window, named(ui.root, "searchShelfTile_place_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("place:Ottawa"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2020-05-0", "2020-05-1"}), kWorkerMs);
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString()); // the word is the chip now
        typeText(ui.window, "tok");
        QTRY_COMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("tok"));
        QCOMPARE(labels(suggestions(ui)->property("towns")), QString()); // a place is chosen
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #910: a town typed with a letter missing is offered, and its tile takes the word and shows the town's photos.
    void aMisspelledTownIsOffered() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-typo", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedShelfCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET latitude = 34.596, longitude = -120.138 WHERE asset_id IN ('2021-07-0', '2022-02-0');");
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        chitra::TownNames *towns = ui.backend->townNames();
        QSignalSpy wereNamed(towns, &chitra::TownNames::changed);
        towns->setDelay(0);
        towns->consider();
        QTRY_VERIFY_WITH_TIMEOUT(wereNamed.count() == 1 && towns->isIdle(), kWorkerMs);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        typeText(ui.window, "solvng");
        QTRY_COMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("solvng"));
        QTRY_VERIFY(named(ui.root, "searchShelfTile_place_0"));
        QTRY_VERIFY2(accessibleName(named(ui.root, "searchShelfTile_place_0")).startsWith("Solvang"),
                     qPrintable(accessibleName(named(ui.root, "searchShelfTile_place_0"))));
        QVERIFY(!ui.backend->search()->property("active").toBool()); // offered, not searched for
        click(ui.window, named(ui.root, "searchShelfTile_place_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("place:Solvang"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2021-07-0", "2022-02-0"}), kWorkerMs);
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString()); // the word is the chip now
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #744: towns are enough to show the shelf: undated photos of two towns in one state, and nobody named, offer
    // nothing else.
    void townsAloneFillTheShelf() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-towns-alone", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET local_day = 0;"
                                        "UPDATE assets SET latitude = 36.974, longitude = -122.030 WHERE rowid % 2 = 0;"
                                        "UPDATE assets SET latitude = 36.600, longitude = -121.894 WHERE rowid % 2 = 1;");
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        chitra::TownNames *towns = ui.backend->townNames();
        QSignalSpy wereNamed(towns, &chitra::TownNames::changed);
        towns->setDelay(0);
        towns->consider();
        QTRY_VERIFY_WITH_TIMEOUT(wereNamed.count() == 1 && towns->isIdle(), kWorkerMs);
        pressChar(ui.window, '/');
        QQuickItem *shelf = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((shelf = named(ui.root, "searchShelf")), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(suggestions(ui)->isReady(), kWorkerMs);
        settle(ui.window);
        QVERIFY(!shelf->property("shown").toBool()); // nothing to offer
        typeText(ui.window, "mon");
        QTRY_VERIFY_WITH_TIMEOUT(shelf->property("shown").toBool(), kWorkerMs);
        // Monterey, and a town near its photos (#894).
        QTRY_COMPARE(tilesShown(ui), (QStringList{"place", "place", "dates"}));
        QVERIFY2(accessibleName(named(ui.root, "searchShelfTile_place_1")).startsWith("Near "),
                 qPrintable(accessibleName(named(ui.root, "searchShelfTile_place_1"))));
        click(ui.window, named(ui.root, "searchShelfTile_place_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("place:Monterey"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->rowModel()->totalAssets(), 324, kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Dates…: the months in one row, the newest in sight; a drag from December to January chooses both, and
    // the grid shows exactly their photos. The wheel scrolls the row; a click on a month shows its days.
    void datesAcrossNewYearByDraggingPictures() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-dates", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        const qreal shelfBottom = sceneRect(shelf).bottom();
        click(ui.window, named(ui.root, "searchShelfTile_dates_0"));
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(pictures->isVisible());
        settle(ui.window);
        QCOMPARE(sceneRect(shelf).bottom(), shelfBottom); // the photos stay where they were
        QCOMPARE(sceneRect(named(ui.root, "gridArea")).top(), sceneRect(shelf).bottom());
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus()); // a click leaves the keyboard where it was
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20261201") && inViewport(named(pictures, "searchDatesPicture_20261201"), pictures));

        // The wheel, as everywhere in the app (WheelScroller): a notch up to older months, a third of the row, and
        // down again; over the timeline too. A touchpad follows the fingers.
        auto *scroller = named(ui.root, "searchDates")->findChild<QObject *>("searchDatesWheelScroller");
        QVERIFY(scroller);
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        const auto x = [&] { return pictures->property("contentX").toReal(); };
        const auto notch = [&](QQuickItem *over, int notches) {
            clock.advance(300); // not one fast spin with the next
            waylandWheel(ui.window, over, notches);
            QTRY_VERIFY(scrollStopped(scroller));
        };
        const qreal newest = x();
        notch(pictures, 1);
        QVERIFY2(qAbs(x() - (newest - pictures->width() / 3)) < 1, qPrintable(QString("%1 from %2").arg(x()).arg(newest)));
        notch(pictures, -1);
        QCOMPARE(x(), newest);
        notch(named(ui.root, "searchDatesTimeline"), 1);
        QVERIFY2(qAbs(x() - (newest - pictures->width() / 3)) < 1, qPrintable(QString("%1 from %2").arg(x()).arg(newest)));
        const qreal before = x();
        touchpadScroll(ui.window, pictures->mapToScene(QPointF(pictures->width() / 2, pictures->height() / 2)), 60, 10, 8, Qt::Horizontal);
        QTRY_VERIFY(scrollStopped(scroller));
        QVERIFY2(x() < before - 20, qPrintable(QString("%1 from %2").arg(x()).arg(before)));

        // A drag from December 2025 to January 2026, scrolled into sight.
        QQuickItem *december = nullptr, *january = nullptr;
        for (int i = 0; i < 12; ++i) {
            december = named(pictures, "searchDatesPicture_20251201");
            january = named(pictures, "searchDatesPicture_20260101");
            if (december && january && inViewport(december, pictures) && inViewport(january, pictures))
                break;
            notch(pictures, december && inViewport(december, pictures) ? -1 : 1);
        }
        QVERIFY(december && january && inViewport(december, pictures) && inViewport(january, pictures));
        settle(ui.window);
        const QPoint from = december->mapToScene(QPointF(december->width() / 2, 20)).toPoint();
        const QPoint to = january->mapToScene(QPointF(january->width() / 2, 20)).toPoint();
        QTest::mouseMove(ui.window, from);
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, from);
        for (int i = 1; i <= 6; ++i) {
            QTest::mouseMove(ui.window, from + (to - from) * i / 6);
            QTest::qWait(10);
        }
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, to);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:Dec 2025 \u2013 Jan 2026"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 12, kWorkerMs);
        QStringList stretch;
        for (const QString &month : {QStringLiteral("2025-12"), QStringLiteral("2026-01")})
            for (int i = 0; i < 6; ++i)
                stretch << month + "-" + QString::number(i);
        QCOMPARE(shownIds(ui), stretch);
        QVERIFY(pictures->isVisible()); // still choosing
        ui.snapshot("dates");

        // Shift and a click: from the stretch chosen to that month.
        QQuickItem *november = named(pictures, "searchDatesPicture_20251101");
        if (!november || !inViewport(november, pictures)) {
            notch(pictures, 1);
            QTRY_VERIFY((november = named(pictures, "searchDatesPicture_20251101")) && inViewport(november, pictures));
        }
        click(ui.window, november, Qt::ShiftModifier);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:Nov 2025 \u2013 Jan 2026"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 18, kWorkerMs);

        // Shift and a drag from past its end back into it: all that the drag went over, with the stretch chosen.
        QQuickItem *february = nullptr;
        for (int i = 0; i < 6; ++i) {
            february = named(pictures, "searchDatesPicture_20260201");
            december = named(pictures, "searchDatesPicture_20251201");
            if (february && december && inViewport(february, pictures) && inViewport(december, pictures))
                break;
            notch(pictures, february && inViewport(february, pictures) ? 1 : -1);
        }
        QVERIFY(february && december && inViewport(february, pictures) && inViewport(december, pictures));
        waitForClicks(ui);
        {
            const QPoint from = february->mapToScene(QPointF(february->width() / 2, 20)).toPoint();
            const QPoint to = december->mapToScene(QPointF(december->width() / 2, 20)).toPoint();
            QTest::mouseMove(ui.window, from);
            QTest::mousePress(ui.window, Qt::LeftButton, Qt::ShiftModifier, from);
            for (int i = 1; i <= 6; ++i) {
                QTest::mouseMove(ui.window, from + (to - from) * i / 6);
                QTest::qWait(10);
            }
            QCOMPARE(named(ui.root, "searchShelf")->property("chosenFirst").toInt(), 20251101); // what it shows
            QCOMPARE(named(ui.root, "searchShelf")->property("chosenLast").toInt(), 20260228);
            QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::ShiftModifier, to);
        }
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:Nov 2025 \u2013 Feb 2026"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 24, kWorkerMs);
        waitForClicks(ui);

        // A click on a month: its days, and that month alone. The second click of a double-click there isn't one on
        // what came under the pointer. Long enough to outlast the waits below with headroom (#743).
        {
            QStyleHints *hints = QGuiApplication::styleHints();
            const int interval = hints->mouseDoubleClickInterval();
            hints->setMouseDoubleClickInterval(kWorkerMs * 3);
            const auto restore = qScopeGuard([&] { hints->setMouseDoubleClickInterval(interval); });
            auto *decemberMonth = named(pictures, "searchDatesPicture_20251201");
            const QPoint at = decemberMonth->mapToScene(QPointF(decemberMonth->width() / 2, 20)).toPoint();
            QTest::mouseMove(ui.window, at);
            QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
            QVERIFY(named(ui.root, "searchShelf")->property("clicksPaused").toBool());
            QTRY_VERIFY(named(pictures, "searchDatesPicture_20251215"));
            settle(ui.window);
            QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
            QVERIFY(named(ui.root, "searchShelf")->property("clicksPaused").toBool()); // that click came in time
        }
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:December 2025"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QCOMPARE(chipsOf(ui), QString("date:December 2025"));
        QCOMPARE(pictures->property("count").toInt(), 1); // the one day of December with photos
        QCOMPARE(accessibleName(named(pictures, "searchDatesPicture_20251215")), QString("Dec 15, 2025, 6 photos")); // the first of its year
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 6, kWorkerMs);

        // Clicking the date chip in the field opens the picker on it again, after Esc left it.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!pictures->isVisible());
        QQuickItem *chip = nullptr;
        QTRY_VERIFY((chip = named(ui.root, "searchChip0")));
        click(ui.window, chip);
        QTRY_VERIFY(pictures->isVisible());
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20251215"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Along the timeline: a drag over whole months chooses them, and an edge of the chosen stretch moves.
    void datesByDraggingTheTimeline() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-timeline", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        click(ui.window, named(ui.root, "searchShelfTile_dates_0"));
        auto *timeline = named(ui.root, "searchDatesTimeline");
        QTRY_VERIFY(timeline->isVisible());
        settle(ui.window);
        const qreal step = timeline->width() / 108; // January 2018 to December 2026
        const auto at = [&](int bar) { return timeline->mapToScene(QPointF((bar + 0.5) * step, 8)).toPoint(); };
        const auto drag = [&](QPoint from, QPoint to) {
            QTest::mouseMove(ui.window, from);
            QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, from);
            for (int i = 1; i <= 6; ++i) {
                QTest::mouseMove(ui.window, from + (to - from) * i / 6);
                QTest::qWait(10);
            }
            QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, to);
        };
        drag(at(14), at(17)); // March to June 2019
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:Mar \u2013 Jun 2019"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 24, kWorkerMs);
        QVERIFY(shownIds(ui).first() == "2019-03-0" && shownIds(ui).last() == "2019-06-5");
        // The row shows those months.
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20190301") && inViewport(named(pictures, "searchDatesPicture_20190301"), pictures));

        // Its end, dragged back by two months.
        settle(ui.window);
        drag(timeline->mapToScene(QPointF(18 * step - 1, 8)).toPoint(), at(15));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:Mar \u2013 Apr 2019"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 12, kWorkerMs);

        // A stretch of days: the edge dragged goes to the start or end of a month, the other keeps its day (#710).
        chitra::SearchController *search = ui.backend->search();
        const auto stretch = [&] {
            QVERIFY(search->pickDates(20190316, 20190408));
            QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:Mar 16 \u2013 Apr 8, 2019"), kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
            QTRY_VERIFY(timeline->isVisible());
            settle(ui.window);
        };
        stretch();
        drag(timeline->mapToScene(QPointF(16 * step - 1, 8)).toPoint(), at(17)); // the end to June
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:Mar 16 \u2013 Jun 30, 2019"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 18, kWorkerMs);
        QCOMPARE(shownIds(ui).value(0), QString("2019-04-0")); // not March 15th's
        stretch();
        drag(timeline->mapToScene(QPointF(14 * step + 1, 8)).toPoint(), at(12)); // the start to January
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:Jan 1 \u2013 Apr 8, 2019"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 18, kWorkerMs);
        QCOMPARE(shownIds(ui).value(17), QString("2019-03-5"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // An edge of the chosen stretch, clicked without a move, changes nothing; where months are so narrow that both edges
    // are in reach, the one nearer the pointer moves (#710).
    void timelineEdgesGoByThePointer() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-timeline-edges", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QVERIFY(openShelf(ui));
        click(ui.window, named(ui.root, "searchShelfTile_dates_0"));
        auto *timeline = named(ui.root, "searchDatesTimeline");
        QTRY_VERIFY(timeline->isVisible());
        chitra::SearchController *search = ui.backend->search();
        const auto stretch = [&](int first, int last, const QString &chip) {
            QVERIFY(chipsOf(ui) == "date:" + chip || search->pickDates(first, last));
            QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), "date:" + chip, kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
            QTRY_VERIFY(timeline->isVisible());
            settle(ui.window);
        };
        const auto point = [&](qreal x) { return timeline->mapToScene(QPointF(x, 8)).toPoint(); };
        const auto drag = [&](QPoint from, QPoint to) {
            QTest::mouseMove(ui.window, from);
            QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, from);
            for (int i = 1; i <= 6; ++i) {
                QTest::mouseMove(ui.window, from + (to - from) * i / 6);
                QTest::qWait(10);
            }
            QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, to);
        };
        // A click just outside either edge of March 16 to April 8, 2019 (bars 14 and 15 of 108), in the month beside it.
        qreal step = timeline->width() / 108;
        for (const qreal x : {16 * step + 2, 14 * step - 2}) {
            stretch(20190316, 20190408, QString("Mar 16 \u2013 Apr 8, 2019"));
            QTest::mouseMove(ui.window, point(x));
            QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, point(x));
            QVERIFY2(!search->isRunning(), qPrintable(QString::number(x / step)));
            QCOMPARE(chipsOf(ui), QString("date:Mar 16 \u2013 Apr 8, 2019"));
        }

        // Months under 6 pixels: January 2019's end, dragged to March, moves the end.
        ui.window->resize(600, 740);
        QTRY_COMPARE(ui.window->contentItem()->width(), qreal(600));
        settle(ui.window);
        step = timeline->width() / 108;
        QVERIFY2(step < 6, qPrintable(QString::number(step)));
        stretch(20190101, 20190131, QString("January 2019"));
        drag(point(13 * step), point(14.5 * step));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:Jan \u2013 Mar 2019"), kWorkerMs);
        // And its start, dragged back to November, moves the start.
        stretch(20190101, 20190131, QString("January 2019"));
        drag(point(12 * step), point(10.5 * step));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:Nov 2018 \u2013 Jan 2019"), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A count that brings other pictures or bars during a drag ends the drag: what it went over isn't where it was, and
    // letting go chooses nothing (#710, #738).
    void aSyncDuringADragEndsIt() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-drag-sync", "en", false, [](const QString &data, const QString &root) {
            return seedShelfCatalog(data, root) && execCatalog(data, "UPDATE assets SET is_deleted = 1 WHERE asset_id LIKE '2019-02-%';");
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 642);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        chitra::SearchController *search = ui.backend->search();
        click(ui.window, named(ui.root, "searchShelfTile_dates_0"));
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(pictures->isVisible());
        QMetaObject::invokeMethod(shelf, "showMonths", Q_ARG(QVariant, 20190101));
        QQuickItem *january = nullptr, *march = nullptr;
        QTRY_VERIFY((january = named(pictures, "searchDatesPicture_20190101")) && (march = named(pictures, "searchDatesPicture_20190301"))
                    && inViewport(january, pictures) && inViewport(march, pictures));
        QVERIFY(!named(pictures, "searchDatesPicture_20190201"));
        settle(ui.window);
        const QPoint from = january->mapToScene(QPointF(january->width() / 2, 20)).toPoint();
        const QPoint to = march->mapToScene(QPointF(march->width() / 2, 20)).toPoint();
        QTest::mouseMove(ui.window, from);
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, from);
        QTest::mouseMove(ui.window, (from + to) / 2);
        QTest::mouseMove(ui.window, to);
        QCOMPARE(shelf->property("chosenFirst").toInt(), 20190101);
        QCOMPARE(shelf->property("chosenLast").toInt(), 20190331);
        // February comes back.
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE assets SET is_deleted = 0 WHERE asset_id LIKE '2019-02-%';"));
        search->catalogChanged();
        countAgain(ui);
        QTRY_VERIFY_WITH_TIMEOUT(named(pictures, "searchDatesPicture_20190201"), kWorkerMs);
        QCOMPARE(shelf->property("chosenFirst").toInt(), 0);
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, to);
        QVERIFY(!search->isRunning());
        QCOMPARE(chipsOf(ui), QString());

        // Along the timeline: a photo of December 2017 comes first, and a bar with it.
        auto *timeline = named(ui.root, "searchDatesTimeline");
        settle(ui.window);
        const qreal step = timeline->width() / 108;
        const QPoint start = timeline->mapToScene(QPointF(12.5 * step, 8)).toPoint(); // January 2019
        QTest::mouseMove(ui.window, start);
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, start);
        QTest::mouseMove(ui.window, timeline->mapToScene(QPointF(14.5 * step, 8)).toPoint());
        QCOMPARE(shelf->property("chosenFirst").toInt(), 20190101);
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE assets SET local_day = 20171215 WHERE asset_id = '2018-01-0';"));
        search->catalogChanged();
        countAgain(ui);
        QTRY_COMPARE_WITH_TIMEOUT(suggestions(ui)->bars().size(), 109, kWorkerMs);
        QTRY_COMPARE(shelf->property("chosenFirst").toInt(), 0);
        settle(ui.window);
        const QPoint end = timeline->mapToScene(QPointF(15.5 * timeline->width() / 109, 8)).toPoint(); // March 2019
        QTest::mouseMove(ui.window, end);
        QCOMPARE(shelf->property("chosenFirst").toInt(), 0);
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QVERIFY(!search->isRunning());
        QCOMPARE(chipsOf(ui), QString());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Down from the field into the shelf, Right, Enter picks, Up goes back; Dates… and its levels by keyboard.
    void shelfByKeyboard() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-keys", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        auto *tiles = named(ui.root, "searchShelfTiles");
        auto *shelf = named(ui.root, "searchShelf");
        pressKey(ui.window, Qt::Key_Down);
        QVERIFY(tiles->hasActiveFocus());
        QCOMPARE(shelf->property("currentTile").toInt(), 0);
        const QVariantList tileList = shelf->property("tiles").toList();
        const auto place = std::find_if(tileList.cbegin(), tileList.cend(), [](const QVariant &tile) { return tile.toMap().value("kind") == "place"; });
        QVERIFY(place != tileList.cend());
        for (int i = 0; i < place - tileList.cbegin(); ++i)
            pressKey(ui.window, Qt::Key_Right);
        QCOMPARE(shelf->property("currentTile").toInt(), int(place - tileList.cbegin()));
        pressKey(ui.window, Qt::Key_Home); // John Adams
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1", "2020-05-0", "2025-12-0", "2026-01-0"}), kWorkerMs);
        QVERIFY(tiles->hasActiveFocus()); // still here, for the next
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());

        // Dates… by keyboard: the months of his photos take the keys, the newest current; Shift and an arrow
        // choose a stretch, Enter one month and shows its days, Esc goes back.
        waitForLists(ui);
        pressKey(ui.window, Qt::Key_End);
        pressKey(ui.window, Qt::Key_Return);
        auto *keys = named(ui.root, "searchDatesKeys");
        QTRY_VERIFY(keys->hasActiveFocus());
        auto *pictures = named(ui.root, "searchDatesPictures");
        QCOMPARE(pictures->property("count").toInt(), 4); // March 2019, May 2020, December 2025, January 2026
        QTRY_COMPARE(pictures->property("currentIndex").toInt(), 3);
        pressKey(ui.window, Qt::Key_Left);
        pressKey(ui.window, Qt::Key_Left, Qt::ShiftModifier);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, date:May 2020 \u2013 Dec 2025"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2020-05-0", "2025-12-0"}), kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, date:May 2020"), kWorkerMs);
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20200515"));
        pressKey(ui.window, Qt::Key_Up); // to the months
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20200501"));
        QCOMPARE(pictures->property("currentIndex").toInt(), 1);
        QVERIFY(keys->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Up); // to the tiles, on Dates…
        QVERIFY(tiles->hasActiveFocus());
        QCOMPARE(shelf->property("currentTile").toInt(), shelf->property("tiles").toList().size() - 1);
        pressKey(ui.window, Qt::Key_Up); // to the field
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        pressKey(ui.window, Qt::Key_Tab); // Tab goes there too, and Shift+Tab back
        QVERIFY(tiles->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());

        // Down and Tab go on from the shelf to the photos, where letters are shortcuts and arrows move.
        for (const Qt::Key key : {Qt::Key_Down, Qt::Key_Tab}) {
            pressKey(ui.window, key);
            QVERIFY(tiles->hasActiveFocus());
            QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());
            pressKey(ui.window, key);
            QVERIFY(ui.hasVisibleLibraryFocus());
            QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
            QCOMPARE(chipsOf(ui), QString("person:John Adams, date:May 2020")); // the search stays
            QCOMPARE(ui.backend->activeView(), QString("search"));
            pressChar(ui.window, '/');
            QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        }
        // From the days of the picker one Esc does, too.
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_End);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(keys->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        QVERIFY(ui.hasVisibleLibraryFocus());
        QCOMPARE(ui.backend->activeView(), QString("search"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #911: a pick leaves the keyboard in the search, so no photo has the ring until Enter goes to them, which searches
    // for nothing again.
    void aPickRingsNoPhotoUntilEnter() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-ring", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        click(ui.window, named(ui.root, "searchShelfTile_person_0"));
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1", "2020-05-0", "2025-12-0", "2026-01-0"}), kWorkerMs);
        waitForLists(ui);
        const auto ringed = [&] {
            QStringList keys;
            const QImage frame = grabScene(ui.window);
            for (const QString &id : shownIds(ui)) {
                auto *tile = ui.visibleTile("icloud|" + id);
                if (!tile)
                    continue;
                const QPoint px = (tile->mapToScene(QPointF(1, tile->height() / 2)) * frame.devicePixelRatio()).toPoint();
                if (frame.rect().contains(px) && frame.pixelColor(px) == ui.theme->property("accent").value<QColor>())
                    keys << id;
            }
            return keys;
        };
        QTRY_VERIFY(ui.visibleTile("icloud|2026-01-0"));
        QCOMPARE(ringed(), QStringList());
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        QSignalSpy runs(ui.backend->search(), &chitra::SearchController::runningChanged);
        named(ui.root, "searchInput")->forceActiveFocus();
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        QTRY_COMPARE(ringed(), QStringList{"2026-01-0"});
        QCOMPARE(runs.size(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A search comes back as a recent search, which picks it again, and goes with Delete or its menu.
    void recentSearchesComeBackAndGo() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-recent", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        QVERIFY(!tilesShown(ui).contains("recent"));
        typeText(ui.window, "john 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1"}), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(suggestions(ui)->recents().size(), 1, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs); // Enter closed the shelf, and the photos have the keys
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        pressChar(ui.window, '/');
        typeText(ui.window, "japan canada");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(suggestions(ui)->recents().size(), 2, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);

        QVERIFY(openShelf(ui));
        QCOMPARE(tilesShown(ui).mid(0, 3), (QStringList{"recent", "recent", "person"}));
        auto *recent = named(ui.root, "searchShelfTile_recent_1");
        QCOMPARE(accessibleName(recent), QString("Recent search: John and 2019")); // its chips, as the field had them
        click(ui.window, recent);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John, date:2019"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1"}), kWorkerMs);
        QCOMPARE(accessibleName(named(ui.root, "searchShelfTile_recent_1")), QString("Recent search: John and 2019")); // where it was

        // Delete on a focused recent search, and Remove from its menu.
        pressKey(ui.window, Qt::Key_Escape);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QVERIFY(openShelf(ui));
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Delete);
        QCOMPARE(suggestions(ui)->recents().size(), 1);
        QCOMPARE(suggestions(ui)->recents().first().toMap().value("label").toString(), QString("Japan or Canada")); // John's went: picked again, it was the newest
        QTRY_VERIFY(named(ui.root, "searchShelfTiles")->hasActiveFocus());
        rightClick(ui.window, named(ui.root, "searchShelfTile_recent_0"));
        QQuickItem *remove = nullptr;
        QTRY_VERIFY((remove = named(ui.root, "contextMenuItem_forget")) && remove->isVisible());
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible()); // the menu is the shelf's
        click(ui.window, remove);
        QTRY_COMPARE(suggestions(ui)->recents().size(), 0);
        QTRY_VERIFY(!tilesShown(ui).contains("recent"));
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A description or one place alone comes back too, also over results, but the search shown; typing narrows
    // them, and a pick moves no tile while the shelf is open.
    void everySearchComesBack() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-recent-single", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        worker.find({"2021-07-0"}); // snow
        const auto recentNames = [&] {
            QStringList out;
            for (int i = 0; i < int(tilesShown(ui).count("recent")); ++i)
                out << accessibleName(named(ui.root, QStringLiteral("searchShelfTile_recent_%1").arg(i))).section(": ", 1);
            return out.join(", ");
        };
        const QStringList japan{"2019-03-0", "2019-03-1", "2019-03-2"};
        const auto openAgain = [&] {
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
            pressChar(ui.window, '/');
            QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        };
        QVERIFY(openShelf(ui));
        typeText(ui.window, "snow");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), QStringList{"2021-07-0"}, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        pressChar(ui.window, '/');
        typeText(ui.window, "japan");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), japan, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);

        // Over the results of the one: the other.
        pressChar(ui.window, '/');
        QTRY_COMPARE(recentNames(), QString("snow"));
        pressKey(ui.window, Qt::Key_Escape);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QVERIFY(openShelf(ui));
        QTRY_COMPARE(recentNames(), QString("Japan, snow"));
        QCOMPARE(tilesShown(ui).first(), QString("recent"));

        typeText(ui.window, "sno"); // the second of them, the first of those left
        QTRY_COMPARE(recentNames(), QString("snow"));
        click(ui.window, named(ui.root, "searchShelfTile_recent_0"));
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), QStringList{"2021-07-0"}, kWorkerMs);
        QCOMPARE(ui.backend->search()->text(), QString("snow"));
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QCOMPARE(recentNames(), QString("Japan, snow")); // though "snow" is first now
        openAgain();
        QTRY_COMPARE(recentNames(), QString("Japan"));

        // What is typed narrows them; one it finds takes the place of what was typed too.
        typeText(ui.window, " xy");
        QTRY_COMPARE(recentNames(), QString());
        pressKey(ui.window, Qt::Key_Backspace);
        pressKey(ui.window, Qt::Key_Backspace);
        typeText(ui.window, "jap");
        QTRY_COMPARE(recentNames(), QString("Japan"));
        waitForClicks(ui); // the last one was at the same spot
        click(ui.window, named(ui.root, "searchShelfTile_recent_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("place:Japan"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), japan, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString());
        QCOMPARE(ui.backend->search()->text(), QString());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A name is found with a hyphen for its space, and the pick takes all that was typed for it.
    void aHyphenFindsANameWithASpace() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-hyphen", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "snow thomas-jef");
        QTRY_COMPARE_WITH_TIMEOUT(tilesShown(ui).value(0), QString("person"), kWorkerMs);
        QTRY_VERIFY(accessibleName(named(ui.root, "searchShelfTile_person_0")).startsWith("Thomas Jefferson"));
        QVERIFY(!named(ui.root, "searchShelfTile_person_1") || !named(ui.root, "searchShelfTile_person_1")->isVisible());
        click(ui.window, named(ui.root, "searchShelfTile_person_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:Thomas Jefferson"), kWorkerMs);
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("snow"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A group of countries is found by what else it is called, and the pick takes all of that name.
    void aGroupIsFoundByItsOtherName() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-group", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "snow eastern as");
        // By the last word, as every tile: Asia has it too.
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchShelfTile_place_1")
                                     && accessibleName(named(ui.root, "searchShelfTile_place_1")).startsWith("East Asia"), kWorkerMs);
        click(ui.window, named(ui.root, "searchShelfTile_place_1"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("place:East Asia"), kWorkerMs);
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("snow"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Typing finds any name in one, also where a list has no spaces between them.
    void recentSearchesAreFoundByEachName() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-recent-ja", "ja", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        using Chip = chitra::SearchChip;
        suggestions(ui)->remember({{Chip{Chip::Person, "Anna", "Anna", {"Anna"}}, Chip{Chip::Person, "Ben", "Ben", {"Ben"}},
                                    Chip{Chip::Words, "exit", "exit", {}}}, {}}, {});
        QVERIFY(openShelf(ui));
        QTRY_VERIFY(tilesShown(ui).contains("recent"));
        QVERIFY(!suggestions(ui)->recents().first().toMap().value("label").toString().contains(' '));
        for (const char *typed : {"ann", "ben", "exi"}) {
            pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
            typeText(ui.window, typed);
            QTRY_VERIFY2(suggestions(ui)->typed() == typed && tilesShown(ui).contains("recent"), typed);
        }
        typeText(ui.window, "x");
        QTRY_VERIFY(!tilesShown(ui).contains("recent"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // As many tiles as fit: the first of every kind before a second of any, people first after that.
    void tilesFillTheWidth() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-width", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        for (const char *described : {"snow", "beach"}) { // recent searches among them
            suggestions(ui)->remember({{}, described}, {});
            suggestions(ui)->endSearch();
        }
        QVERIFY(openShelf(ui));
        int shownCount = 0;
        const auto check = [&](int minimum) {
            const QStringList shown = tilesShown(ui);
            shownCount = int(shown.size());
            QVERIFY2(shown.size() >= minimum, qPrintable(shown.join(' ')));
            for (const QString &kind : {QStringLiteral("recent"), QStringLiteral("person"), QStringLiteral("place"), QStringLiteral("year"),
                                        QStringLiteral("dates")})
                QVERIFY2(shown.contains(kind), qPrintable(shown.join(' ')));
            QVERIFY(shown.count("person") >= shown.count("place") && shown.count("person") >= shown.count("year"));
            // In order of kind, and all of them whole inside the shelf, none over another.
            auto *shelf = named(ui.root, "searchShelf");
            QRectF last;
            QStringList kinds;
            for (const QString &kind : shown) {
                if (kinds.isEmpty() || kinds.last() != kind)
                    kinds << kind;
            }
            QCOMPARE(kinds, (QStringList{"recent", "person", "place", "year", "dates"}));
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (item->objectName().startsWith("searchShelfTile_")) {
                    const QRectF rect = sceneRect(item);
                    QVERIFY2(sceneRect(shelf).contains(rect), qPrintable(item->objectName()));
                }
                for (QQuickItem *child : item->childItems())
                    walk(child);
            };
            walk(shelf);
        };
        ui.window->resize(1400, 740);
        settle(ui.window);
        check(7);
        const int wide = shownCount;
        ui.window->resize(780, 740);
        QTRY_VERIFY(tilesShown(ui).size() < wide);
        settle(ui.window);
        check(4);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Right to left: the tiles from the right, none over another, and the photos still under the shelf.
    void shelfReadsRightToLeft() {
        // Arabic with its own digits (ar_EG), which Omarchy's registry may not choose.
        QTemporaryDir noRegistry;
        const QByteArray omarchy = qgetenv("OMARCHY_PATH");
        qputenv("OMARCHY_PATH", noRegistry.path().toUtf8());
        const auto restore = qScopeGuard([&] { omarchy.isNull() ? qunsetenv("OMARCHY_PATH") : qputenv("OMARCHY_PATH", omarchy); });
        UiHarness ui;
        QVERIFY(ui.init("shelf-rtl", "ar", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        QCOMPARE(sceneRect(named(ui.root, "gridArea")).top(), sceneRect(shelf).bottom());
        auto *first = named(ui.root, "searchShelfTile_person_0");
        auto *dates = named(ui.root, "searchShelfTile_dates_0");
        QVERIFY(sceneRect(first).left() > sceneRect(dates).right()); // people on the right, Dates… on the left
        QVERIFY(sceneRect(shelf).right() - sceneRect(first).right() < 24);
        QList<QRectF> rects;
        std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
            if (item->objectName().startsWith("searchShelfTile_"))
                rects << sceneRect(item);
            for (QQuickItem *child : item->childItems())
                walk(child);
        };
        walk(shelf);
        for (int i = 0; i < rects.size(); ++i)
            for (int j = i + 1; j < rects.size(); ++j)
                QVERIFY(!rects[i].intersects(rects[j]));
        // Years in the language's digits, as the counts and the chips have them.
        const QString arabic2026 = QStringLiteral("\u0662\u0660\u0662\u0666");
        QCOMPARE(QLocale().zeroDigit(), QStringLiteral("\u0660"));
        QVERIFY2(accessibleName(named(ui.root, "searchShelfTile_year_0")).startsWith(arabic2026), qPrintable(accessibleName(named(ui.root, "searchShelfTile_year_0"))));
        click(ui.window, dates);
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(pictures->isVisible());
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20261201") && inViewport(named(pictures, "searchDatesPicture_20261201"), pictures));
        settle(ui.window);
        QStringList years;
        for (QQuickItem *year : timelineYears(ui))
            years << year->property("text").toString();
        QVERIFY2(years.contains(arabic2026), qPrintable(years.join(' ')));
        // The newest month is the leftmost: the row runs right to left.
        auto *november = named(pictures, "searchDatesPicture_20261101");
        QVERIFY(november && sceneRect(november).left() > sceneRect(named(pictures, "searchDatesPicture_20261201")).right());
        QVERIFY(sceneRect(named(ui.root, "searchDatesBack")).left() > sceneRect(pictures).right());
        ui.snapshot("rtl");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A double-click on a photo while the shelf is open opens that photo: the first click closes the shelf, and
    // the photos wait for the second where they were.
    void doubleClickOnAPhotoOpensIt() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-dclick", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        QQuickItem *photo = ui.visibleTile("icloud|2026-12-1");
        QVERIFY(photo);
        // Two clicks with the frames between them that a person's double-click has.
        const QPoint at = photo->mapToScene(QPointF(photo->width() / 2, photo->height() / 2)).toPoint();
        QTest::mouseMove(ui.window, at);
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at, 1);
        settle(ui.window);
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at, 1);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerOpen(), kWorkerMs);
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|2026-12-1"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A press anywhere but on the field and the shelf closes the shelf, and does what it does there (#745).
    void aPressElsewhereClosesTheShelf_data() {
        QTest::addColumn<QString>("where");
        for (const char *where : {"barSpace", "viewHeading", "photoCount", "sidebarItem", "sidebarSpace", "dayHeader", "daySelect", "timelineRail", "photo"})
            QTest::newRow(where) << QString(where);
    }

    void aPressElsewhereClosesTheShelf() {
        QFETCH(QString, where);
        UiHarness ui;
        QVERIFY(ui.init("shelf-outside-" + where, "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        if (where == "daySelect") { // the days have their buttons while photos are selected
            click(ui.window, ui.visibleTile("icloud|2026-12-3"), Qt::ControlModifier);
            QTRY_COMPARE(ui.backend->selectedCount(), 1);
        }
        QVERIFY(openShelf(ui));
        // Over the bar's room, how it is read would stand, and in the count's place with it.
        if (where != "barSpace" && where != "photoCount")
            typeText(ui.window, "tho");
        settle(ui.window);

        const auto middle = [](const QRectF &rect) { return rect.center().toPoint(); };
        QPoint at;
        if (where == "barSpace") {
            at = middle(sceneRect(named(ui.root, "searchReadingRoom")));
        } else if (where == "viewHeading" || where == "photoCount") {
            QQuickItem *item = named(ui.root, where == "photoCount" ? "photoCountLabel" : "viewHeading");
            QVERIFY(item->isVisible());
            at = middle(sceneRect(item));
        } else if (where == "sidebarItem") {
            at = middle(sceneRect(named(ui.root, "navFavorites")));
        } else if (where == "sidebarSpace") {
            const QRectF side = sceneRect(named(ui.root, "sidebar"));
            at = QPoint(side.center().x(), side.bottom() - 4);
        } else if (where == "dayHeader") {
            QQuickItem *header = nullptr;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (!header && item->isVisible() && item->property("isHeader").toBool())
                    header = item;
                for (QQuickItem *child : item->childItems())
                    walk(child);
            };
            walk(named(ui.root, "gridList"));
            QVERIFY(header);
            at = QPoint(sceneRect(header).left() + 30, sceneRect(header).center().y());
        } else if (where == "daySelect") {
            QQuickItem *button = nullptr;
            QTRY_VERIFY((button = named(ui.root, "daySelectButton")) && button->isVisible());
            settle(ui.window);
            at = middle(sceneRect(button));
        } else if (where == "timelineRail") {
            at = middle(sceneRect(named(ui.root, "scrubberRail")));
        } else {
            at = middle(sceneRect(ui.visibleTile("icloud|2026-12-3")));
        }
        const QString typed = named(ui.root, "searchInput")->property("text").toString();
        QTest::mouseMove(ui.window, at);
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        if (where == "sidebarItem")
            QTRY_COMPARE(ui.backend->activeView(), QString("favorites")); // in the one click
        else
            QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), typed); // what was typed stays
        QVERIFY(!named(ui.root, "searchInput")->hasActiveFocus()); // and what is typed now is for the photos
        if (where == "daySelect")
            QTRY_VERIFY(ui.backend->selectedCount() > 1); // the day too
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The note on a search that goes by likeness is not part of the search field: a press there closes the shelf.
    // The chips stay, and a click in the field opens it again.
    void aPressOnTheFaceNoteClosesTheShelf() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-note", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        click(ui.window, named(ui.root, "searchShelfTile_person_0"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "byFaceNote")->isVisible(), kWorkerMs);
        waitForLists(ui);
        QVERIFY(named(ui.root, "searchShelf")->property("shown").toBool());
        click(ui.window, named(ui.root, "byFaceNote"));
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        QCOMPARE(chipsOf(ui), QString("person:John Adams"));
        click(ui.window, named(ui.root, "searchInput"));
        QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Presses on the field, how it is read and the shelf leave it open, and so does the wheel over the photos.
    void aPressInTheSearchKeepsTheShelfOpen() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-inside", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        const auto press = [&](const QPointF &scene) {
            QTest::mouseMove(ui.window, scene.toPoint());
            QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, scene.toPoint());
            settle(ui.window);
            QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        };
        press(QPointF(sceneRect(shelf).left() + 3, sceneRect(shelf).bottom() - 3)); // no tile there
        press(sceneRect(named(ui.root, "searchIcon")).center());
        press(sceneRect(named(ui.root, "searchInput")).center());
        typeText(ui.window, "2019");
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchReadingPiece0"), kWorkerMs);
        settle(ui.window);
        press(sceneRect(named(ui.root, "searchReadingPiece0")).center());
        const QPointF photos = sceneRect(named(ui.root, "gridArea")).center();
        QWheelEvent wheel(photos, ui.window->mapToGlobal(photos), QPoint(), QPoint(0, -120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(ui.window, &wheel);
        settle(ui.window);
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The recording says when the shelf opened, why it closed and what kind of thing was picked there.
    void theRecordingSaysHowTheShelfWasUsed() {
        const TestRecording recording;
        UiHarness ui;
        QVERIFY(ui.init("shelf-recording", "en", false, seedShelfCatalog));
        QVERIFY(ui.backend->recording());
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        auto *loader = named(ui.root, "searchShelfLoader");
        QVERIFY(openShelf(ui));
        click(ui.window, named(ui.root, "viewHeading")); // outside
        click(ui.window, named(ui.root, "viewHeading")); // with nothing to close: not why the next one closes
        QTRY_VERIFY(!loader->isVisible());
        click(ui.window, named(ui.root, "searchInput"));
        QTRY_VERIFY(loader->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!loader->isVisible());
        click(ui.window, named(ui.root, "searchInput"));
        QTRY_VERIFY(loader->isVisible());
        settle(ui.window);
        click(ui.window, named(ui.root, "searchShelfTile_person_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams"), kWorkerMs);
        waitForLists(ui);
        pressKey(ui.window, Qt::Key_Return); // a search run
        QTRY_VERIFY(!loader->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs); // its answer is for the photos
        click(ui.window, named(ui.root, "searchInput"));
        QTRY_VERIFY(loader->isVisible());
        named(ui.root, "gridArea")->forceActiveFocus(); // the keyboard goes elsewhere
        QTRY_VERIFY(!loader->isVisible());

        chitra::rec::finish();
        QStringList shelf;
        for (const QString &name : QDir(recording.dir).entryList({"*.jsonl"}, QDir::Files, QDir::Name)) {
            QFile file(QDir(recording.dir).filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            for (const QByteArray &line : file.readAll().split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("ev").toString() == "shelf")
                    shelf << (o.value("action").toString() + " " + o.value("reason").toString() + o.value("kind").toString()).trimmed();
            }
        }
        QCOMPARE(shelf, (QStringList{"open", "close outside", "open", "close escape", "open", "pick person", "close search",
                                     "open", "close focus"}));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Two quick clicks on a tile pick it once: not also what comes under the pointer after the first.
    void twoClicksOnATilePickOneThing() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-twice", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QStyleHints *hints = QGuiApplication::styleHints();
        const int interval = hints->mouseDoubleClickInterval();
        // Exceeds the combined kWorkerMs waits between the first click and the clicksPaused check (#743).
        hints->setMouseDoubleClickInterval(kWorkerMs * 3);
        const auto restore = qScopeGuard([&] { hints->setMouseDoubleClickInterval(interval); });
        QVERIFY(openShelf(ui));
        auto *adams = named(ui.root, "searchShelfTile_person_0");
        const QPoint at = adams->mapToScene(QPointF(adams->width() / 2, 30)).toPoint();
        QTest::mouseMove(ui.window, at);
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams"), kWorkerMs);
        waitForLists(ui); // Jefferson is under the pointer now
        QCOMPARE(accessibleName(named(ui.root, "searchShelfTile_person_0")), QString("Thomas Jefferson, in 2 photos with John Adams"));
        QVERIFY(named(ui.root, "searchShelf")->property("clicksPaused").toBool());
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QCOMPARE(chipsOf(ui), QString("person:John Adams"));
        // Restore the normal double-click interval so the pause finishes promptly, then click again.
        hints->setMouseDoubleClickInterval(interval);
        waitForClicks(ui);
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, person:Thomas Jefferson"), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Five chips in a window of an ordinary size: the field makes room for every one, all of each name shown.
    // Where they can't fit, the newest stay, each whole, with no "and" or "×" cut off at the start.
    void manyChipsAllShowWhole() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-chips", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        ui.window->resize(1280, 800);
        QTRY_COMPARE(ui.window->contentItem()->width(), 1280.0);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "john adams thomas jefferson japan canada 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, person:Thomas Jefferson, place:Japan, place:Canada, date:2019"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        pressChar(ui.window, '/');
        QTRY_VERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        auto *chips = named(ui.root, "searchChips");
        // Laid out for the room there is, which comes after the field opens.
        QTRY_COMPARE(chips->width(), chips->property("contentWidth").toReal());
        settle(ui.window);
        const auto check = [&](int first) {
            const QRectF room = sceneRect(chips);
            for (int i = 0; i < 5; ++i) {
                auto *chip = named(ui.root, QStringLiteral("searchChip%1").arg(i));
                QVERIFY2(chip, qPrintable(QString::number(i)));
                const QRectF rect = sceneRect(chip);
                if (i < first) { // out of sight altogether
                    QVERIFY2(rect.right() <= room.left() + 0.5, qPrintable(QString("chip %1 to %2, room from %3").arg(i).arg(rect.right()).arg(room.left())));
                    continue;
                }
                QVERIFY2(rect.left() >= room.left() - 0.5 && rect.right() <= room.right() + 0.5,
                         qPrintable(QString("chip %1 at %2-%3 in %4-%5").arg(i).arg(rect.left()).arg(rect.right()).arg(room.left()).arg(room.right())));
                auto *label = named(chip, "searchChipLabel");
                QVERIFY2(!label->property("truncated").toBool(), qPrintable(label->property("text").toString()));
                if (auto *join = named(ui.root, QStringLiteral("searchChipJoin%1").arg(i)); i > first && join && join->isVisible())
                    QVERIFY2(sceneRect(join).left() >= room.left() - 0.5, qPrintable(QString::number(i)));
            }
            QVERIFY2(sceneRect(named(ui.root, "searchInput")).width() >= 90, // room to type
                     qPrintable(QString::number(sceneRect(named(ui.root, "searchInput")).width())));
        };
        check(0);
        // A narrow window: the newest chips that fit. Wait until keepLater finishes
        // positionViewAtEnd() after the layout narrows chipList's width to fitted (#782).
        ui.window->resize(760, 740);
        QTRY_VERIFY(chips->width() < chips->property("contentWidth").toReal()
                    && chips->width() == chips->property("fitted").toReal()
                    && chips->property("atXEnd").toBool());
        settle(ui.window);
        const qreal left = sceneRect(chips).left();
        int first = 0;
        while (first < 5 && sceneRect(named(ui.root, QStringLiteral("searchChip%1").arg(first))).left() < left - 0.5)
            ++first;
        QVERIFY2(first > 0 && first < 5, qPrintable(QString::number(first)));
        check(first);
        QVERIFY(!named(ui.root, QStringLiteral("searchChipJoin%1").arg(first))->isVisible()
                || sceneRect(named(ui.root, QStringLiteral("searchChipJoin%1").arg(first))).right() <= left + 0.5);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A chip's × leaves the keyboard in the field, with the shelf: the next Backspace is the field's, not Delete Photo.
    void removingAChipKeepsTheKeyboardInTheField() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-remove-chip", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "john adams japan 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, place:Japan, date:2019"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        pressChar(ui.window, '/');
        QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        click(ui.window, named(ui.root, "searchChipRemove1"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, date:2019"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1"}), kWorkerMs);
        settle(ui.window);
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        pressKey(ui.window, Qt::Key_Backspace); // the last chip back as words, in the field
        QTRY_COMPARE(chipsOf(ui), QString("person:John Adams"));
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("2019"));
        QVERIFY(!ui.window->findChild<QObject *>("deleteDialog")->property("opened").toBool());

        // The only chip, with nothing typed: the photos are back, and the keyboard stays in the field (#710).
        for (int i = 0; i < 4; ++i)
            pressKey(ui.window, Qt::Key_Backspace);
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString());
        QCOMPARE(chipsOf(ui), QString("person:John Adams"));
        click(ui.window, named(ui.root, "searchChipRemove0"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QCOMPARE(chipsOf(ui), QString());
        settle(ui.window);
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Backspace);
        settle(ui.window);
        QVERIFY(!ui.window->findChild<QObject *>("deleteDialog")->property("opened").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Enter with nothing typed right after a pick, and the × of the only chip shown while another pick is on its way,
    // keep what was picked: the field goes by the pick, not by the chips it shows yet (#710). The events come one after
    // the other with no event loop between them, so that the search a pick starts can't answer before the next one.
    void aPickOnItsWayIsNotEnded() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-pick-on-its-way", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        const auto sendClick = [&](QQuickItem *item) {
            QVERIFY(item && item->isVisible());
            const QPointF at = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
            for (const QEvent::Type type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
                QMouseEvent event(type, at, at, ui.window->mapToGlobal(at), Qt::LeftButton,
                                  type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
                QCoreApplication::sendEvent(ui.window, &event);
            }
        };
        auto *adams = named(ui.root, "searchShelfTile_person_0");
        QVERIFY(adams);
        QTest::mouseMove(ui.window, adams->mapToScene(QPointF(adams->width() / 2, adams->height() / 2)).toPoint());
        sendClick(adams);
        QVERIFY(ui.backend->search()->isRunning());
        QCOMPARE(chipsOf(ui), QString()); // none in the field yet
        QKeyEvent press(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, "\r"), release(QEvent::KeyRelease, Qt::Key_Return, Qt::NoModifier, "\r");
        QCoreApplication::sendEvent(ui.window, &press);
        QCoreApplication::sendEvent(ui.window, &release);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QCOMPARE(chipsOf(ui), QString("person:John Adams"));
        QCOMPARE(ui.backend->activeView(), QString("search"));
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1", "2020-05-0", "2025-12-0", "2026-01-0"}), kWorkerMs);

        // Jefferson picked, and Adams's × before Jefferson is in the field: Jefferson is searched for.
        pressChar(ui.window, '/');
        QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        waitForLists(ui);
        waitForClicks(ui);
        auto *jefferson = named(ui.root, "searchShelfTile_person_0");
        QVERIFY(jefferson);
        QCOMPARE(accessibleName(jefferson).section(',', 0, 0), QString("Thomas Jefferson"));
        QTest::mouseMove(ui.window, jefferson->mapToScene(QPointF(jefferson->width() / 2, jefferson->height() / 2)).toPoint());
        auto *remove = named(ui.root, "searchChipRemove0");
        sendClick(jefferson);
        QVERIFY(ui.backend->search()->isRunning());
        QCOMPARE(chipsOf(ui), QString("person:John Adams"));
        sendClick(remove);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QCOMPARE(chipsOf(ui), QString("person:Thomas Jefferson"));
        QCOMPARE(ui.backend->activeView(), QString("search"));
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1", "2021-07-0"}), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // After the library is removed, the shelf waits again for whole lists: not years first and then places that move
    // the tiles under the pointer (#710).
    void aRemovedLibraryWaitsForWholeLists() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-forgotten", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        chitra::SearchSuggestions *lists = suggestions(ui);
        ui.backend->search()->forgetLibrary(); // the places are named again only when the catalog says so
        QTRY_VERIFY_WITH_TIMEOUT(!lists->years().isEmpty() && !lists->isCounting(), kWorkerMs); // counted
        settle(ui.window);
        QVERIFY(!lists->isReady());
        QVERIFY(!shelf->property("shown").toBool());
        ui.backend->search()->catalogChanged();
        countAgain(ui); // the names are read when it opens again
        QTRY_VERIFY_WITH_TIMEOUT(lists->isReady(), kWorkerMs);
        QVERIFY(!lists->places().isEmpty());
        QTRY_VERIFY(shelf->property("shown").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A photo dated 1970 and one dated 9999 leave the timeline as few bars as the months between the others, and the
    // picker opens on the newest month (#710).
    void farApartDatesKeepTheTimelineSmall() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-far-apart", "en", false, [](const QString &data, const QString &root) {
            return seedShelfCatalog(data, root)
                && execCatalog(data, "UPDATE assets SET local_day = 19700101, capture_epoch_ms = 43200000 WHERE asset_id = '2018-01-0';"
                                     "UPDATE assets SET local_day = 99991231, capture_epoch_ms = 253402257600000 WHERE asset_id = '2026-12-0';");
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QVERIFY(openShelf(ui));
        click(ui.window, named(ui.root, "searchShelfTile_dates_0"));
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(pictures->isVisible());
        QTRY_VERIFY(named(pictures, "searchDatesPicture_99991201") && inViewport(named(pictures, "searchDatesPicture_99991201"), pictures));
        settle(ui.window);
        // January 1970, the years between, January 2018 to December 2026, the years after, December 9999.
        QCOMPARE(suggestions(ui)->bars().size(), 112);
        auto *timeline = named(ui.root, "searchDatesTimeline");
        QVERIFY2(timeline->childItems().size() < 200, qPrintable(QString::number(timeline->childItems().size())));
        QStringList years;
        const QList<QQuickItem *> labels = timelineYears(ui);
        for (QQuickItem *year : labels)
            years << year->property("text").toString();
        QVERIFY2(years.contains("9999") && years.contains("2020"), qPrintable(years.join(' ')));
        for (int i = 0; i < labels.size(); ++i)
            for (int j = i + 1; j < labels.size(); ++j)
                QVERIFY2(!sceneRect(labels[i]).adjusted(-2, 0, 2, 0).intersects(sceneRect(labels[j])), qPrintable(years.join(' ')));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Typing while the keyboard is in the shelf goes on in the field, Backspace too.
    void typingInTheShelfGoesToTheField() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-type", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        auto *input = named(ui.root, "searchInput");
        // "?" too, which is typed, not the window's shortcut for the list of shortcuts (#710).
        pressKey(ui.window, Qt::Key_Down);
        QVERIFY(named(ui.root, "searchShelfTiles")->hasActiveFocus());
        pressChar(ui.window, '?');
        QVERIFY(input->hasActiveFocus());
        QCOMPARE(input->property("text").toString(), QString("?"));
        QVERIFY(!ui.window->findChild<QObject *>("help")->property("opened").toBool());
        // Backspace takes a whole emoji, not half of it (#710).
        input->setProperty("text", QString::fromUtf8("?\xF0\x9F\x98\x80"));
        input->setProperty("cursorPosition", 3);
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(named(ui.root, "searchShelfTiles")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Backspace);
        QCOMPARE(input->property("text").toString(), QString("?"));
        pressKey(ui.window, Qt::Key_Backspace);
        QCOMPARE(input->property("text").toString(), QString());
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(named(ui.root, "searchShelfTiles")->hasActiveFocus());
        typeText(ui.window, "thox");
        QVERIFY(input->hasActiveFocus());
        QCOMPARE(input->property("text").toString(), QString("thox"));
        pressKey(ui.window, Qt::Key_Down); // nothing to read another way: to the shelf again
        QTRY_VERIFY(named(ui.root, "searchShelfTiles")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Backspace);
        QVERIFY(input->hasActiveFocus());
        QCOMPARE(input->property("text").toString(), QString("tho"));
        QTRY_COMPARE(tilesShown(ui), (QStringList{"person", "dates"}));

        // From the date picker too, which goes back to the tiles that follow the text.
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_End);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(named(ui.root, "searchDatesKeys")->hasActiveFocus());
        typeText(ui.window, "m");
        QVERIFY(input->hasActiveFocus());
        QCOMPARE(input->property("text").toString(), QString("thom"));
        QTRY_VERIFY(!named(ui.root, "searchDatesPictures")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Ctrl+V and the other shortcuts that edit text, pressed in the shelf, are the field's: the keyboard goes there and
    // the field takes the key (#710).
    void editingKeysInTheShelfGoToTheField() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-paste", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QVERIFY(openShelf(ui));
        auto *input = named(ui.root, "searchInput");
        QGuiApplication::clipboard()->setText("sunset");
        const auto cleared = qScopeGuard([] { QGuiApplication::clipboard()->clear(); });
        pressKey(ui.window, Qt::Key_Down);
        QVERIFY(named(ui.root, "searchShelfTiles")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_V, Qt::ControlModifier);
        QVERIFY(input->hasActiveFocus());
        QCOMPARE(input->property("text").toString(), QString("sunset"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A count that leaves nothing to offer hides the shelf: the keyboard it had goes back to the field, where the
    // arrows and Enter are the field's again rather than those of a shelf no longer on screen (#710). Here the count
    // of the shelf opened again after a change, which comes after the keyboard went into the old tiles (#738).
    void anEmptiedShelfGivesBackTheKeyboard() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-emptied", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        auto *input = named(ui.root, "searchInput");
        auto *tiles = named(ui.root, "searchShelfTiles");
        // Washington, by keyboard: his one photo is all the shelf has to offer then, its month.
        typeText(ui.window, "wash");
        QTRY_COMPARE(tilesShown(ui), (QStringList{"person", "dates"}));
        pressKey(ui.window, Qt::Key_Down);
        QVERIFY(tiles->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:George Washington"), kWorkerMs);
        waitForLists(ui);
        QVERIFY(shelf->property("shown").toBool());
        QVERIFY(tiles->hasActiveFocus());

        // It is hidden while the shelf is closed: nothing is left.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE assets SET is_hidden = 1 WHERE asset_id = '2022-02-0';"));
        ui.backend->search()->catalogChanged();
        worker.holdIndex(true); // the count waits for the index
        pressChar(ui.window, '/'); // the shelf opens again, with the old tiles
        QTRY_VERIFY(shelf->property("shown").toBool());
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(tiles->hasActiveFocus());
        QVERIFY(shelf->property("shown").toBool());
        QVERIFY(suggestions(ui)->isCounting());
        worker.holdIndex(false);
        QTRY_VERIFY_WITH_TIMEOUT(suggestions(ui)->isReady() && !suggestions(ui)->isCounting(), kWorkerMs);
        QTRY_VERIFY(!shelf->property("shown").toBool());
        QVERIFY(input->hasActiveFocus());
        QVERIFY(!shelf->property("holdsKeyboard").toBool());
        pressKey(ui.window, Qt::Key_Down); // nothing to go down to but the photos
        QVERIFY(!input->hasActiveFocus());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The field is one place in every use: at rest over the results, typed in, with the shelf's keys, and back. Its
    // start and its end stay where they are, so a click into the results or the field moves nothing sideways.
    void theFieldStaysPutWhileItIsUsed_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<int>("width");
        for (const char *language : {"en", "ar"}) {
            for (const int width : {1500, 1120, 760, 720})
                QTest::addRow("%s-%d", language, width) << QString(language) << width;
        }
    }
    void theFieldStaysPutWhileItIsUsed() {
        QFETCH(QString, language);
        QFETCH(int, width);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("shelf-put-%1-%2").arg(language).arg(width), language, false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->resize(width, 740);
        QTRY_COMPARE(ui.window->contentItem()->width(), qreal(width));
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        auto *box = named(ui.root, "searchBox"), *info = named(ui.root, "gridInfoButton");
        settle(ui.window);
        const QRectF resting = sceneRect(box);
        const auto end = [&](const QRectF &rect) { return language == "ar" ? rect.left() : rect.right(); };

        QVERIFY(openShelf(ui));
        settle(ui.window);
        const QRectF used = sceneRect(box);
        QCOMPARE(end(used), end(resting)); // it only grows, from the buttons
        typeText(ui.window, "john adams");
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchReadingPiece0"), kWorkerMs);
        settle(ui.window);
        QCOMPARE(sceneRect(box), used);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->totalCount() == 5 && !ui.backend->search()->isRunning(), kWorkerMs);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        settle(ui.window);
        QVERIFY(ui.snapshot("results"));
        // In a narrow window the chip may need more than the text did, from the same end.
        const QRectF shown = sceneRect(box);
        if (width > 1000)
            QCOMPARE(shown, used);
        QCOMPARE(end(shown), end(used));
        const QRectF button = sceneRect(info);
        for (int i = 0; i < 2; ++i) {
            click(ui.window, named(ui.root, "searchInput"));
            QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
            settle(ui.window);
            QCOMPARE(sceneRect(box), shown);
            QCOMPARE(sceneRect(info), button);
            pressKey(ui.window, Qt::Key_Down); // into the shelf
            settle(ui.window);
            QCOMPARE(sceneRect(box), shown);
            click(ui.window, named(ui.root, "gridBar")->findChild<QQuickItem *>("viewHeading"));
            QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
            settle(ui.window);
            QCOMPARE(sceneRect(box), shown);
            QCOMPARE(sceneRect(info), button);
            QCOMPARE(ui.backend->activeView(), QString("search"));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Enter hands the keyboard to the photos at once, not when a slow answer comes: what is typed meanwhile is a
    // shortcut, as the closed shelf says, and the answer takes it from nobody.
    void enterHandsOverTheKeyboardBeforeTheAnswer() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-slow", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "john adams");
        worker.holdIndex(true);
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(ui.backend->search()->isRunning());
        QVERIFY(ui.hasVisibleLibraryFocus());
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        const bool sidebar = ui.window->property("sidebarOpen").toBool();
        pressChar(ui.window, 's');
        QCOMPARE(ui.window->property("sidebarOpen").toBool(), !sidebar);
        // Typing the next one while it runs: its answer leaves the keyboard there.
        pressChar(ui.window, '/');
        QTRY_VERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 5, kWorkerMs);
        settle(ui.window);
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Esc over results takes back what was changed and not searched for: the field says again what the photos are of.
    void escTakesBackAnEditOfTheSearchShown() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-revert", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "john adams 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, date:2019"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 2, kWorkerMs);
        pressChar(ui.window, '/');
        QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        pressKey(ui.window, Qt::Key_End); // beside the chips there are
        pressKey(ui.window, Qt::Key_Backspace); // the date, back as words
        QCOMPARE(chipsOf(ui), QString("person:John Adams"));
        typeText(ui.window, "x");
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(chipsOf(ui), QString("person:John Adams, date:2019"));
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString());
        QVERIFY(ui.hasVisibleLibraryFocus());
        QCOMPARE(ui.backend->activeView(), QString("search"));
        QCOMPARE(ui.backend->totalCount(), 2);
        pressKey(ui.window, Qt::Key_Escape); // and the next ends the search
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // What was typed after a pick, or after Enter, goes with Esc; the search still running for them goes on.
    void escKeepsTheSearchThatRuns() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-esc-running", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        auto *input = named(ui.root, "searchInput");
        const auto typeAndEscape = [&] {
            typeText(ui.window, "x");
            QCOMPARE(input->property("text").toString(), QString("x"));
            QVERIFY(ui.backend->search()->isRunning());
            pressKey(ui.window, Qt::Key_Escape);
            QVERIFY(ui.hasVisibleLibraryFocus());
            QVERIFY(ui.backend->search()->isRunning());
            worker.holdIndex(false);
            QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
            QCOMPARE(input->property("text").toString(), QString());
        };
        worker.holdIndex(true);
        click(ui.window, named(ui.root, "searchShelfTile_person_0"));
        typeAndEscape();
        if (QTest::currentTestFailed())
            return;
        QCOMPARE(ui.backend->activeView(), QString("search"));
        const QString person = chipsOf(ui);
        QVERIFY2(person.startsWith("person:"), qPrintable(person));

        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_End); // beside the chips there are
        typeText(ui.window, "2019");
        worker.holdIndex(true);
        pressKey(ui.window, Qt::Key_Return);
        pressChar(ui.window, '/');
        QTRY_VERIFY(input->hasActiveFocus());
        pressKey(ui.window, Qt::Key_End); // beside the chips there are
        typeAndEscape();
        if (QTest::currentTestFailed())
            return;
        QCOMPARE(chipsOf(ui), person + ", date:2019");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Esc on a word's reading, which goes with what was typed: the photos have the keyboard, and Tab goes on from there.
    // So does going back to another view.
    void escFromAReadingGoesToThePhotos() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-esc-reading", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "john adams");
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchReadingPiece0"), kWorkerMs);
        settle(ui.window);
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QCOMPARE(ui.window->activeFocusItem()->objectName(), QString("searchReadingPiece0"));
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY2(ui.hasVisibleLibraryFocus(), qPrintable(ui.window->activeFocusItem()->objectName()));
        settle(ui.window);
        QVERIFY2(ui.hasVisibleLibraryFocus(), qPrintable(ui.window->activeFocusItem()->objectName()));
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString());
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY2(ui.window->activeFocusItem()->objectName().startsWith("timeline"), qPrintable(ui.window->activeFocusItem()->objectName()));

        click(ui.window, named(ui.root, "navFavorites"));
        QTRY_COMPARE(ui.backend->activeView(), QString("favorites"));
        pressChar(ui.window, '/');
        QTRY_VERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        typeText(ui.window, "john adams");
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchReadingPiece0"), kWorkerMs);
        settle(ui.window);
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QCOMPARE(ui.window->activeFocusItem()->objectName(), QString("searchReadingPiece0"));
        ui.backend->goBack();
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Tab leaves the date picker for the photos as it does the tiles, from its months and its days: not to its Back.
    void tabLeavesTheDatePicker() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-tab-dates", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        for (const bool days : {false, true}) {
            QVERIFY(openShelf(ui));
            pressKey(ui.window, Qt::Key_Down);
            pressKey(ui.window, Qt::Key_End);
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(named(ui.root, "searchDatesKeys")->hasActiveFocus());
            if (days) {
                pressKey(ui.window, Qt::Key_Return);
                QTRY_VERIFY_WITH_TIMEOUT(!chipsOf(ui).isEmpty() && !ui.backend->search()->isRunning(), kWorkerMs);
                QVERIFY(named(ui.root, "searchDatesKeys")->hasActiveFocus());
            }
            QVERIFY(named(ui.root, "searchDatesBack")->isVisible());
            pressKey(ui.window, Qt::Key_Tab);
            QVERIFY2(named(ui.root, "gridArea")->hasActiveFocus(), qPrintable(ui.window->activeFocusItem()->objectName()));
            QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A menu that opens and closes after the search was left gives the keyboard back to the photos, and no shelf opens
    // for a moment: a press on the bar used to leave it in the field, out of sight.
    void aMenuAfterTheSearchLeavesTheShelfClosed() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-menu", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        QSignalSpy open(ui.window, SIGNAL(searchShelfOpenChanged()));
        const QPoint button = sceneRect(named(ui.root, "applicationMenuButton")).center().toPoint();
        QTest::mousePress(ui.window, Qt::LeftButton, {}, button);
        settle(ui.window); // a hand takes a moment to let go
        QTest::mouseRelease(ui.window, Qt::LeftButton, {}, button);
        QObject *menu = ui.window->findChild<QObject *>("applicationMenu");
        QTRY_VERIFY(menu && menu->property("opened").toBool());
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("visible").toBool());
        settle(ui.window);
        QVERIFY(!named(ui.root, "searchInput")->hasActiveFocus());
        QCOMPARE(open.size(), 1); // closed, and never open again
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Tab and Shift+Tab go the same way there and back: what is before the search, the field, the shelf, the photos, the
    // rail. The shelf is a stop only on the way out of the field.
    void tabGoesThereAndBack() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-tab", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        const auto at = [&] { auto *item = ui.window->activeFocusItem(); return item ? item->objectName() : QString(); };
        pressKey(ui.window, Qt::Key_Tab);
        QCOMPARE(at(), QString("searchShelfTiles"));
        pressKey(ui.window, Qt::Key_Tab);
        QCOMPARE(at(), QString("gridArea"));
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY2(at().startsWith("timeline"), qPrintable(at()));
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QCOMPARE(at(), QString("gridArea"));
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QCOMPARE(at(), QString("searchInput"));
        QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        waitForLists(ui);
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY2(!ui.window->property("searchFocused").toBool(), qPrintable(at()));
        const QString before = at();
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY2(at() == "searchInput", qPrintable(before + " to " + at()));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Wherever the keyboard is in the search, letters go to the text: on a chip too, where they went nowhere.
    void lettersOnAChipGoToTheField() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-chip-type", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "john adams 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, date:2019"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        auto *input = named(ui.root, "searchInput");
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY(named(ui.root, "searchChipRemove1")->hasActiveFocus());
        typeText(ui.window, "s?");
        QVERIFY(input->hasActiveFocus());
        QCOMPARE(input->property("text").toString(), QString("s?"));
        QVERIFY(!ui.window->findChild<QObject *>("help")->property("opened").toBool());
        // Backspace on a chip removes it, as Delete does.
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY(named(ui.root, "searchChipRemove1")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Backspace);
        QTRY_VERIFY_WITH_TIMEOUT(chipsOf(ui).startsWith("person:John Adams") && !chipsOf(ui).contains("date"), kWorkerMs);
        QVERIFY(input->hasActiveFocus());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The photos slide to their new place as the shelf comes and goes (0 ms in the other tests): drawn on the way, and
    // where the layout has them at the end.
    void thePhotosSlideForTheShelf() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-slide", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->setProperty("shelfSlideMs", 400);
        auto *area = named(ui.root, "gridArea"), *photos = named(ui.root, "gridViewportClip");
        settle(ui.window);
        const qreal top = sceneRect(area).top(), bottom = sceneRect(photos).bottom();
        QList<qreal> seen;
        qreal gap = 0; // below the photos
        const auto watch = connect(ui.window, &QQuickWindow::beforeSynchronizing, ui.window, [&] { // the GUI thread waits
            seen << sceneRect(area).top();
            gap = std::max(gap, bottom - sceneRect(photos).bottom());
        }, Qt::DirectConnection);
        QSignalSpy resized(photos, &QQuickItem::heightChanged);
        const auto stop = qScopeGuard([&] { disconnect(watch); });
        QVERIFY(openShelf(ui));
        QTRY_COMPARE(sceneRect(area).top(), top + 128);
        const auto between = [&] { return std::count_if(seen.cbegin(), seen.cend(), [&](qreal y) { return y > top + 1 && y < top + 127; }); };
        QVERIFY(between() > 0);
        QVERIFY(std::is_sorted(seen.cbegin(), seen.cend())); // down, never back
        QTRY_COMPARE(photos->height(), area->height());
        QCOMPARE(resized.size(), 1); // laid out once, not with every frame
        QVERIFY2(gap <= 0.5, qPrintable(QString::number(gap)));
        seen.clear();
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(sceneRect(area).top(), top);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        QVERIFY(between() > 0);
        QVERIFY(std::is_sorted(seen.crbegin(), seen.crend()));
        QVERIFY2(gap <= 0.5, qPrintable(QString::number(gap)));
        QCOMPARE(photos->height(), area->height());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // With the desktop's animations off, they are there at once.
    void thePhotosDontSlideWithoutAnimations() {
        UiHarness ui;
        ui.desktopAnimations = false;
        QVERIFY(ui.init("shelf-no-slide", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->setProperty("shelfSlideMs", 400);
        auto *area = named(ui.root, "gridArea");
        settle(ui.window);
        const qreal top = sceneRect(area).top();
        int between = 0;
        const auto watch = connect(ui.window, &QQuickWindow::beforeSynchronizing, ui.window, [&] {
            const qreal y = sceneRect(area).top();
            between += y > top + 1 && y < top + 127;
        }, Qt::DirectConnection);
        const auto stop = qScopeGuard([&] { disconnect(watch); });
        QVERIFY(openShelf(ui));
        QTRY_COMPARE(sceneRect(area).top(), top + 128);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(sceneRect(area).top(), top);
        QCOMPARE(between, 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Shift and a click go on from a stretch picked a moment before, while its photos are still on their way: the field
    // doesn't have its chip yet (#710).
    void shiftClickGoesOnFromAPickOnItsWay() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-shift-pending", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Home); // John Adams
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams"), kWorkerMs);
        waitForLists(ui);
        pressKey(ui.window, Qt::Key_End);
        pressKey(ui.window, Qt::Key_Return);
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(named(ui.root, "searchDatesKeys")->hasActiveFocus());
        QCOMPARE(pictures->property("count").toInt(), 4); // March 2019, May 2020, December 2025, January 2026
        QTRY_COMPARE(pictures->property("currentIndex").toInt(), 3);
        QQuickItem *may = named(pictures, "searchDatesPicture_20200501");
        QVERIFY(may && inViewport(may, pictures));
        const QPointF at = may->mapToScene(QPointF(may->width() / 2, 20));
        QTest::mouseMove(ui.window, at.toPoint());
        settle(ui.window);
        // Sent at once, without events between: the first pick's answer can't come before the click.
        QKeyEvent press(QEvent::KeyPress, Qt::Key_Left, Qt::ShiftModifier), release(QEvent::KeyRelease, Qt::Key_Left, Qt::ShiftModifier);
        QCoreApplication::sendEvent(ui.window, &press); // December 2025 to January 2026
        QCoreApplication::sendEvent(ui.window, &release);
        QVERIFY(ui.backend->search()->isRunning());
        QCOMPARE(chipsOf(ui), QString("person:John Adams")); // not in the field yet
        for (const QEvent::Type type : {QEvent::MouseButtonPress, QEvent::MouseButtonRelease}) {
            QMouseEvent event(type, at, at, ui.window->mapToGlobal(at), Qt::LeftButton,
                              type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, Qt::ShiftModifier);
            QCoreApplication::sendEvent(ui.window, &event);
        }
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QCOMPARE(chipsOf(ui), QString("person:John Adams, date:May 2020 \u2013 Jan 2026"));
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2020-05-0", "2025-12-0", "2026-01-0"}), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // While another window has the keyboard the shelf stays as it was, and the photos where they were.
    void shelfStaysWhileTheWindowIsInTheBackground() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-inactive", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        auto *loader = named(ui.root, "searchShelfLoader");
        const qreal top = sceneRect(named(ui.root, "gridArea")).top();
        QSignalSpy shown(loader, SIGNAL(visibleChanged()));
        QWindow other;
        other.resize(200, 200);
        other.show();
        other.requestActivate();
        QTRY_VERIFY(other.isActive() && !ui.window->isActive());
        QVERIFY(!named(ui.root, "searchInput")->hasActiveFocus()); // as Qt has it, while in the background
        settle(ui.window);
        QVERIFY(loader->isVisible());
        QCOMPARE(sceneRect(named(ui.root, "gridArea")).top(), top);
        other.hide();
        ui.window->requestActivate();
        QTRY_VERIFY(ui.window->isActive());
        QTRY_VERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        settle(ui.window);
        QVERIFY(loader->isVisible());
        QCOMPARE(shown.size(), 0); // never closed in between
        QCOMPARE(sceneRect(named(ui.root, "gridArea")).top(), top);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Few tiles take more room each, their names on a line of their own over the count.
    void tilesShowTheirNames() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-names", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        useDefaultWindowSize(ui.window);
        QVERIFY(openShelf(ui));
        auto *shelf = named(ui.root, "searchShelf");
        QVERIFY(shelf->property("tileWidth").toInt() < 120); // many tiles
        typeText(ui.window, "geo");
        QTRY_COMPARE(tilesShown(ui), (QStringList{"person", "dates"}));
        settle(ui.window);
        QCOMPARE(shelf->property("tileWidth").toInt(), 140);
        auto *washington = named(ui.root, "searchShelfTile_person_0");
        auto *name = named(washington, "tileName");
        auto *count = named(washington, "tileCount");
        QCOMPARE(name->property("text").toString(), QString("George Washington"));
        QVERIFY(!name->property("truncated").toBool());
        QCOMPARE(count->property("text").toString(), QString("1"));
        QVERIFY(sceneRect(count).top() >= sceneRect(name).bottom() - 0.5); // under it
        QVERIFY(sceneRect(shelf).contains(sceneRect(count)));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // In a narrow window the shelf sits right on the photos, without the empty row the view switcher keeps.
    void narrowWindowHasNoBandUnderTheShelf() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-narrow", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        ui.window->resize(760, 740);
        QTRY_COMPARE(ui.window->contentItem()->width(), 760.0);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        QCOMPARE(sceneRect(named(ui.root, "gridArea")).top(), sceneRect(shelf).bottom());
        QVERIFY(!named(ui.root, "granularitySubBar")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Dates…: the keyboard's place shows on a chosen stretch too; the timeline has a name, and its year labels
    // never run into each other, also where the first year began late.
    void datePickerKeyboardAndTimeline() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-picker", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        worker.faces("p-washington", {"2021-11-0", "2022-02-0", "2024-06-0"}); // from November
        QVERIFY(openShelf(ui));
        typeText(ui.window, "george washington");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:George Washington"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        pressChar(ui.window, '/');
        waitForLists(ui);
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_End);
        pressKey(ui.window, Qt::Key_Return);
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(named(ui.root, "searchDatesKeys")->hasActiveFocus());
        QTRY_COMPARE(pictures->property("count").toInt(), 3);
        pressKey(ui.window, Qt::Key_Left, Qt::ShiftModifier); // February 2022 to June 2024, on February
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:George Washington, date:Feb 2022 \u2013 Jun 2024"), kWorkerMs);
        settle(ui.window);
        auto *february = named(pictures, "searchDatesPicture_20220201");
        QVERIFY(february && february->property("chosen").toBool() && february->property("current").toBool());
        auto *ring = named(february, "focusRing");
        QVERIFY(ring && ring->isVisible());
        const QImage frame = grabScene(ui.window);
        const QPoint edge = (ring->mapToScene(QPointF(ring->width() / 2, 1)) * frame.devicePixelRatio()).toPoint();
        QCOMPARE(frame.pixelColor(edge), named(ui.root, "searchShelf")->property("fg").value<QColor>());
        const QPoint inside = (ring->mapToScene(QPointF(ring->width() / 2, 3)) * frame.devicePixelRatio()).toPoint();
        QCOMPARE(frame.pixelColor(inside), named(ui.root, "searchShelf")->property("accent").value<QColor>());
        // Home goes to the first, and Shift and an arrow choose from there.
        pressKey(ui.window, Qt::Key_Home);
        QCOMPARE(pictures->property("currentIndex").toInt(), 0);
        pressKey(ui.window, Qt::Key_Right, Qt::ShiftModifier);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:George Washington, date:Nov 2021 \u2013 Feb 2022"), kWorkerMs);
        // A screen reader chooses a month as a click does.
        QAccessibleInterface *june = QAccessible::queryAccessibleInterface(named(pictures, "searchDatesPicture_20240601"));
        QVERIFY(june && june->actionInterface());
        june->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:George Washington, date:June 2024"), kWorkerMs);
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20240615")); // its days
        pressKey(ui.window, Qt::Key_Up); // back to the months
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20240601"));

        auto *timeline = named(ui.root, "searchDatesTimeline");
        QCOMPARE(accessibleName(timeline), QString("Photos by month"));
        for (const int width : {1120, 760, 600}) {
            ui.window->resize(width, 740);
            QTRY_COMPARE(ui.window->contentItem()->width(), qreal(width));
            settle(ui.window);
            const QList<QQuickItem *> years = timelineYears(ui);
            QVERIFY2(!years.isEmpty(), qPrintable(QString::number(width)));
            // The dates of the pictures, the bars and the years are three lines, with room between them.
            const QRectF shelf = sceneRect(named(ui.root, "searchShelf")), row = sceneRect(pictures);
            const QRectF plot = sceneRect(named(ui.root, "searchDatesInSight"));
            QVERIFY2(plot.top() >= row.bottom() + 8, qPrintable(QString("%1 after %2").arg(plot.top()).arg(row.bottom())));
            for (QQuickItem *year : years) {
                QVERIFY2(sceneRect(year).top() >= plot.bottom() + 3, qPrintable(QString("%1 after %2").arg(sceneRect(year).top()).arg(plot.bottom())));
                QVERIFY(sceneRect(year).bottom() <= shelf.bottom());
            }
            for (int i = 0; i < years.size(); ++i)
                for (int j = i + 1; j < years.size(); ++j)
                    QVERIFY2(!sceneRect(years[i]).adjusted(-2, 0, 2, 0).intersects(sceneRect(years[j])),
                             qPrintable(QString("%1 and %2 at %3").arg(years[i]->property("text").toString(), years[j]->property("text").toString()).arg(width)));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A tile found by the words typed last takes all of them, also more than one ("thomas jef" for Thomas
    // Jefferson), and leaves the words before them (#710).
    void aPickTakesTheWordsThatFoundIt() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-words", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "snow thomas jef");
        QTRY_COMPARE(tilesShown(ui), (QStringList{"person", "dates"}));
        click(ui.window, named(ui.root, "searchShelfTile_person_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:Thomas Jefferson"), kWorkerMs);
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("snow"));
        // A year, found by its number.
        typeText(ui.window, " 2021");
        QTRY_COMPARE(tilesShown(ui), (QStringList{"year", "dates"}));
        waitForClicks(ui);
        click(ui.window, named(ui.root, "searchShelfTile_year_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:Thomas Jefferson, date:2021"), kWorkerMs);
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("snow"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Someone opened from People, and then the shelf for the first time: the tiles of those in photos with them
    // show their face, and none is left of a library removed since (#710).
    void togetherTilesShowWhoWasOpenedFromPeople() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-faces", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        ui.backend->openPerson("p-adams", "John Adams");
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1", "2020-05-0", "2025-12-0", "2026-01-0"}), kWorkerMs);
        pressChar(ui.window, '/');
        QQuickItem *shelf = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((shelf = named(ui.root, "searchShelf")) && shelf->property("shown").toBool(), kWorkerMs);
        waitForLists(ui);
        auto *jefferson = named(ui.root, "searchShelfTile_person_0");
        QCOMPARE(accessibleName(jefferson), QString("Thomas Jefferson, in 2 photos with John Adams"));
        auto *face = named(jefferson, "togetherFace");
        QTRY_VERIFY(face->isVisible());
        QVERIFY2(shelf->property("chosenFace").toString().startsWith("image://face/crop-adams"), qPrintable(shelf->property("chosenFace").toString()));
        QVERIFY(ui.backend->search()->forgetLibrary());
        QCOMPARE(shelf->property("chosenFace").toString(), QString());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Names from the library are shown as they are, also in tooltips: never read as HTML, where an <img> would be
    // fetched (#710).
    void namesInTooltipsAreShownAsTheyAre() {
        UiHarness ui;
        const QString name = "<b>Bold</b> Bartholomew Montgomery";
        QVERIFY(ui.init("shelf-html", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            return seedShelfCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p-html', '"
                                            + name.toUtf8() + "', 1);");
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        worker.faces("p-html", {"2019-03-0", "2021-07-0"});
        QVERIFY(openShelf(ui));
        typeText(ui.window, "bartholomew");
        QTRY_COMPARE(tilesShown(ui), (QStringList{"person", "dates"}));
        settle(ui.window);
        // The tooltip that opens over an item: the text drawn as it is, all of it.
        const auto shownAsItIs = [&](QQuickItem *over) {
            QTest::mouseMove(ui.window, over->mapToScene(QPointF(over->width() / 2, over->height() / 2)).toPoint());
            QObject *tip = nullptr;
            // Whatever tooltip it is: what an open one draws is in the window's overlay.
            const auto opened = [&] {
                QObject *found = nullptr;
                std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                    if (item->parent() && item->parent()->inherits("QQuickToolTip") && item->parent()->property("opened").toBool())
                        found = item->parent();
                    for (QQuickItem *child : item->childItems())
                        walk(child);
                };
                walk(ui.window->contentItem());
                return found;
            };
            if (!QTest::qWaitFor([&] { return (tip = opened()); }, 5000))
                return QString("no tooltip");
            auto *text = tip->property("contentItem").value<QQuickItem *>();
            const qreal drawn = text->implicitWidth(), plain = QFontMetricsF(text->property("font").value<QFont>()).horizontalAdvance(name);
            return QStringLiteral("%1, %2").arg(tip->property("text").toString()).arg(qAbs(drawn - plain) < 2 ? "whole" : QString::number(drawn) + " of " + QString::number(plain));
        };
        auto *tile = named(ui.root, "searchShelfTile_person_0");
        QVERIFY(named(tile, "tileName")->property("truncated").toBool());
        QCOMPARE(shownAsItIs(named(tile, "tileName")), name + ", whole");
        click(ui.window, tile);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), "person:" + name, kWorkerMs);
        QTRY_VERIFY(named(ui.root, "searchChip0"));
        settle(ui.window);
        auto *label = named(named(ui.root, "searchChip0"), "searchChipLabel");
        QVERIFY(label->property("truncated").toBool());
        QCOMPARE(shownAsItIs(label), name + ", whole");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A description searched for and then typed over: a pick searches for what is typed now, not for the
    // description again (#710).
    void aPickKeepsWhatWasTypedOverTheDescription() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-typed-over", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        worker.find({"2019-03-0", "2021-07-0", "2022-02-0"}); // snow
        QVERIFY(openShelf(ui));
        typeText(ui.window, "snow");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2021-07-0", "2022-02-0"}), kWorkerMs);
        QCOMPARE(ui.backend->search()->text(), QString("snow"));
        pressChar(ui.window, '/'); // all of it selected
        typeText(ui.window, "john");
        QTRY_COMPARE(tilesShown(ui), (QStringList{"person", "dates"}));
        click(ui.window, named(ui.root, "searchShelfTile_person_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QCOMPARE(ui.backend->search()->text(), QString());
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString());
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1", "2020-05-0", "2025-12-0", "2026-01-0"}), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A date chip opens the date picker without a mouse: Shift+Tab to its name, Enter; and a screen reader presses it
    // as a button (#710).
    void dateChipOpensThePickerByKeyboard() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-date-chip", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        typeText(ui.window, "japan 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("place:Japan, date:2019"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        pressChar(ui.window, '/');
        QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        waitForLists(ui);
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY(named(ui.root, "searchChipRemove1")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QQuickItem *open = nullptr;
        QTRY_VERIFY((open = named(ui.root, "searchChipOpen1")) && open->hasActiveFocus());
        QVERIFY(!named(ui.root, "searchChipOpen0")->property("activeFocusOnTab").toBool()); // a place's name does nothing
        QCOMPARE(QQmlProperty(named(ui.root, "searchChip1"), "border.width").read().toInt(), 1); // where the keyboard is
        QVERIFY(named(open, "searchChipLabel")->property("font").value<QFont>().underline());
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(named(ui.root, "searchDatesKeys") && named(ui.root, "searchDatesKeys")->hasActiveFocus());
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20190301") && pictures->property("currentIndex").toInt() >= 0);
        QCOMPARE(pictures->property("currentIndex").toInt(), 0); // March 2019, Japan's first

        pressKey(ui.window, Qt::Key_Escape); // to the photos
        QTRY_VERIFY(!pictures->isVisible());
        QAccessibleInterface *button = QAccessible::queryAccessibleInterface(open);
        QVERIFY(button && button->actionInterface());
        QCOMPARE(button->role(), QAccessible::Button);
        QCOMPARE(button->text(QAccessible::Name), QString("Date: 2019"));
        button->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
        QTRY_VERIFY(pictures->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Esc closed the shelf: it stays closed when the window comes back from the background (#710).
    void escClosesTheShelfAlsoAfterAnotherWindow() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-esc-inactive", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        auto *loader = named(ui.root, "searchShelfLoader");
        const qreal top = sceneRect(named(ui.root, "gridArea")).top();
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!loader->isVisible());
        settle(ui.window);
        const qreal closed = sceneRect(named(ui.root, "gridArea")).top();
        QVERIFY(closed < top);
        QWindow other;
        other.resize(200, 200);
        other.show();
        other.requestActivate();
        QTRY_VERIFY(other.isActive() && !ui.window->isActive());
        other.hide();
        ui.window->requestActivate();
        QTRY_VERIFY(ui.window->isActive());
        QTRY_VERIFY(ui.hasVisibleLibraryFocus()); // not the field: what is typed is for the photos
        settle(ui.window);
        QVERIFY(!loader->isVisible());
        QCOMPARE(sceneRect(named(ui.root, "gridArea")).top(), closed); // the photos stay put
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A click soon after a pick, but elsewhere, is a click of its own: a person and then a year, Dates… and then a
    // month. Only a second click where the first was is that of a double-click (#710).
    void clicksElsewhereAreClicksOfTheirOwn() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-clicks", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        // Long enough for whatever this machine does in between.
        QStyleHints *hints = QGuiApplication::styleHints();
        const int interval = hints->mouseDoubleClickInterval();
        hints->setMouseDoubleClickInterval(10000);
        const auto restore = qScopeGuard([&] { hints->setMouseDoubleClickInterval(interval); });
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        const auto centre = [](QQuickItem *item) { return item->mapToScene(QPointF(item->width() / 2, 30)).toPoint(); };
        auto *year = named(ui.root, "searchShelfTile_year_0");
        const QString yearLabel = accessibleName(year).section(',', 0, 0);
        const QPoint person = centre(named(ui.root, "searchShelfTile_person_0")), yearAt = centre(year);
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, person);
        QVERIFY(shelf->property("clicksPaused").toBool());
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, yearAt);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), "person:John Adams, date:" + yearLabel, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);

        waitForLists(ui);
        auto *dates = named(ui.root, "searchShelfTile_dates_0");
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, centre(dates));
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(pictures->isVisible() && pictures->property("count").toInt() > 0);
        settle(ui.window);
        QVERIFY(shelf->property("clicksPaused").toBool());
        // The month in sight furthest from where Dates… was.
        QQuickItem *first = nullptr;
        const auto away = [&](QQuickItem *item) { return qAbs(centre(item).x() - centre(dates).x()); };
        for (QQuickItem *item : pictures->property("contentItem").value<QQuickItem *>()->childItems()) {
            if (item->objectName().startsWith("searchDatesPicture_") && inViewport(item, pictures) && (!first || away(item) > away(first)))
                first = item;
        }
        QVERIFY(first);
        QVERIFY2(away(first) > 40, qPrintable(QString::number(away(first))));
        const int firstDay = first->objectName().section('_', 1).toInt();
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, centre(first));
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->search()->chips().last().toMap().value("firstDay").toInt() == firstDay, kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Shift and an arrow choose from where the keyboard is in the row shown now, not from where it was in another
    // (#710).
    void shiftChoosesFromTheRowShown() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-anchor", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_End);
        pressKey(ui.window, Qt::Key_Return);
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(named(ui.root, "searchDatesKeys")->hasActiveFocus());
        QTRY_COMPARE(pictures->property("currentIndex").toInt(), pictures->property("count").toInt() - 1);
        pressKey(ui.window, Qt::Key_Left, Qt::ShiftModifier);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QStringLiteral("date:Nov \u2013 Dec 2026"), kWorkerMs);
        // Back to the tiles, and Dates… again: on the days of the date chosen, two months' worth.
        pressKey(ui.window, Qt::Key_Up);
        QTRY_VERIFY(!pictures->isVisible());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(pictures->isVisible() && named(pictures, "searchDatesPicture_20261115"));
        QTRY_COMPARE(pictures->property("count").toInt(), 2);
        QCOMPARE(pictures->property("currentIndex").toInt(), 0);
        pressKey(ui.window, Qt::Key_Right, Qt::ShiftModifier);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QStringLiteral("date:Nov 15 \u2013 Dec 15, 2026"), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A day chosen by a screen reader is where the keyboard is now: Shift and an arrow choose from there (#710).
    void shiftChoosesFromADayPressed() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-anchor-press", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        pressKey(ui.window, Qt::Key_End); // beside the chips there are
        QVERIFY(ui.backend->search()->pickDates(20251115, 20260115)); // the days of November to January
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QStringLiteral("date:Nov 15, 2025 \u2013 Jan 15, 2026"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        pressChar(ui.window, '/'); // the photos took the keyboard
        QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        waitForLists(ui);
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_End);
        pressKey(ui.window, Qt::Key_Return);
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(named(ui.root, "searchDatesKeys")->hasActiveFocus());
        QTRY_COMPARE(pictures->property("count").toInt(), 3);
        QTRY_COMPARE(pictures->property("currentIndex").toInt(), 0);
        pressKey(ui.window, Qt::Key_Right, Qt::ShiftModifier);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QStringLiteral("date:Nov 15 \u2013 Dec 15, 2025"), kWorkerMs);
        QAccessibleInterface *january = QAccessible::queryAccessibleInterface(named(pictures, "searchDatesPicture_20260115"));
        QVERIFY(january && january->actionInterface());
        january->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QStringLiteral("date:Thursday, January 15, 2026"), kWorkerMs);
        QCOMPARE(pictures->property("currentIndex").toInt(), 2);
        pressKey(ui.window, Qt::Key_Left, Qt::ShiftModifier);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QStringLiteral("date:Dec 15, 2025 \u2013 Jan 15, 2026"), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A recent search picked after a word was typed and taken back: the field shows its description, and Enter keeps
    // it (#710).
    void aRecentPickedAfterErasedWordsShowsItsDescription() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-recent-typed", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        worker.find({"2019-03-0", "2021-07-0", "2022-02-0"}); // snow
        chitra::SearchSuggestions *shelf = suggestions(ui);
        using Chip = chitra::SearchChip;
        shelf->remember({{Chip{Chip::Person, "John Adams", "john adams", {"John Adams"}}, chitra::dateChip(20190101, 20191231, QLocale())}, "snow"},
                        "icloud|2019-03-0");
        shelf->endSearch();
        QVERIFY(openShelf(ui));
        auto *input = named(ui.root, "searchInput");
        typeText(ui.window, "x");
        pressKey(ui.window, Qt::Key_Backspace);
        QTRY_COMPARE(tilesShown(ui).first(), QString("recent"));
        click(ui.window, named(ui.root, "searchShelfTile_recent_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, date:2019"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), QStringList{"2019-03-0"}, kWorkerMs);
        QCOMPARE(ui.backend->search()->text(), QString("snow"));
        QCOMPARE(input->property("text").toString(), QString("snow"));
        QVERIFY(input->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QCOMPARE(ui.backend->search()->text(), QString("snow"));
        QCOMPARE(shownIds(ui), QStringList{"2019-03-0"});
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A count that comes while the date picker is open (that of the shelf opened again after a sync): the dates in
    // sight and the keyboard's stay where they were (#710, #738).
    void aRecountKeepsTheDatesInSight() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-recount", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        const int january = suggestions(ui)->months().first().toMap().value("photos").toInt();
        // A photo of January 2018 moves to February while the shelf is closed: the months are counted again when it
        // opens, and that count waits while the keyboard goes into the date picker.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE assets SET local_day = 20180216 WHERE asset_id = '2018-01-0';"));
        ui.backend->search()->catalogChanged();
        worker.holdIndex(true);
        pressChar(ui.window, '/');
        QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(named(ui.root, "searchShelfTiles")->hasActiveFocus());
        QVERIFY(suggestions(ui)->isCounting());
        pressKey(ui.window, Qt::Key_End);
        pressKey(ui.window, Qt::Key_Return);
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(named(ui.root, "searchDatesKeys")->hasActiveFocus());
        QTRY_COMPARE(pictures->property("currentIndex").toInt(), pictures->property("count").toInt() - 1);
        for (int i = 0; i < 30; ++i)
            pressKey(ui.window, Qt::Key_Left);
        settle(ui.window);
        const int current = pictures->property("currentIndex").toInt();
        QCOMPARE(current, pictures->property("count").toInt() - 31);
        const QString currentName = QStringLiteral("searchDatesPicture_%1").arg(20240601);
        QVERIFY(named(pictures, currentName) && named(pictures, currentName)->property("current").toBool());
        QVERIFY(inViewport(named(pictures, currentName), pictures));

        // The count is there.
        QCOMPARE(suggestions(ui)->months().first().toMap().value("photos").toInt(), january);
        worker.holdIndex(false);
        QTRY_VERIFY_WITH_TIMEOUT(suggestions(ui)->isReady() && suggestions(ui)->months().first().toMap().value("photos").toInt() == january - 1, kWorkerMs);
        settle(ui.window);
        QCOMPARE(pictures->property("currentIndex").toInt(), current);
        QVERIFY(named(pictures, currentName) && named(pictures, currentName)->property("current").toBool());
        QVERIFY(inViewport(named(pictures, currentName), pictures));
        QVERIFY(named(ui.root, "searchDatesKeys")->hasActiveFocus());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void shelfScalesOnLargeMonitor() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-large-monitor", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        ui.window->resize(2080, 1386);
        QTRY_COMPARE(ui.window->contentItem()->size(), QSizeF(2080, 1386));
        QQuickItem *shelf = openShelf(ui);
        QVERIFY(shelf);
        settle(ui.window);
        const qreal scaledHeight = sceneRect(shelf).height();
        QVERIFY2(scaledHeight > 155.0, qPrintable(QString::number(scaledHeight)));
        QVERIFY(shelf->property("frameSize").toInt() > 76);
        // Second-pass packing on a wide crowded shelf chooses fewer, wider cards than minTileWidth.
        const QStringList packed = tilesShown(ui);
        QCOMPARE(packed, (QStringList{"person", "person", "person", "person",
                                      "place", "place",
                                      "year", "year", "year", "year",
                                      "dates"}));
        QVERIFY2(shelf->property("tileWidth").toInt() >= 135,
                 qPrintable(QStringLiteral("packed=%1 tileWidth=%2")
                                .arg(packed.join(", ")).arg(shelf->property("tileWidth").toInt())));
        // Face portrait sourceSize stays constant across resizes (no repeated face re-decodes).
        const auto personPicture = [&]() -> QQuickItem * {
            auto *tile = named(ui.root, "searchShelfTile_person_0");
            return tile ? named(tile, "picture") : nullptr;
        };
        QQuickItem *personPic = nullptr;
        QTRY_VERIFY((personPic = personPicture()) != nullptr);
        const QSize faceDecodeSize = personPic->property("sourceSize").toSize();
        QVERIFY(faceDecodeSize.width() > 0 && faceDecodeSize.height() > 0);
        ui.window->resize(1440, 900);
        QTRY_COMPARE(ui.window->contentItem()->size(), QSizeF(1440, 900));
        settle(ui.window);
        QTRY_VERIFY((personPic = personPicture()) != nullptr);
        QCOMPARE(personPic->property("sourceSize").toSize(), faceDecodeSize);
        ui.window->resize(2080, 1386);
        QTRY_COMPARE(ui.window->contentItem()->size(), QSizeF(2080, 1386));
        settle(ui.window);
        QTRY_VERIFY((personPic = personPicture()) != nullptr);
        QCOMPARE(personPic->property("sourceSize").toSize(), faceDecodeSize);
        // Filter to one suggestion so tiles grow to the scaled max width (> 140).
        typeText(ui.window, "geo");
        QTRY_COMPARE(tilesShown(ui), (QStringList{"person", "dates"}));
        settle(ui.window);
        QVERIFY(shelf->property("tileWidth").toInt() > 140);
        // Date picker shares the exact same height, keeps cover sourceSize constant, and caps wheel notch.
        click(ui.window, named(ui.root, "searchShelfTile_dates_0"));
        QTRY_VERIFY(named(ui.root, "searchDates")->isVisible());
        settle(ui.window);
        QCOMPARE(sceneRect(shelf).height(), scaledHeight);
        auto *datePictures = named(ui.root, "searchDatesPictures");
        QVERIFY(datePictures);
        QQuickItem *dateCover = nullptr;
        QTRY_VERIFY((dateCover = named(datePictures, "cover")) != nullptr);
        const QSize dateDecodeSize = dateCover->property("sourceSize").toSize();
        QVERIFY(dateDecodeSize.width() > 0 && dateDecodeSize.height() > 0);
        ui.window->resize(2560, 1440);
        QTRY_COMPARE(ui.window->contentItem()->size(), QSizeF(2560, 1440));
        settle(ui.window);
        QTRY_VERIFY((dateCover = named(datePictures, "cover")) != nullptr);
        QCOMPARE(dateCover->property("sourceSize").toSize(), dateDecodeSize);
        auto *wheel = ui.window->findChild<QObject *>("searchDatesWheelScroller");
        QVERIFY(wheel);
        QVERIFY2(wheel->property("pixelsPerNotch").toReal() <= 480.5,
                 qPrintable(QString::number(wheel->property("pixelsPerNotch").toReal())));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #894: below a town's photos, under a heading, those taken around it: in the grid, by days and dense, and in the
    // viewer, which steps from one to the other. A town that only has photos near it is a tile of the shelf.
    void aTownsPhotosAreFollowedByThoseAroundIt() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-nearby", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET latitude = 34.596, longitude = -120.138 WHERE asset_id IN ('2019-03-0', '2019-03-1', '2019-03-2');" // Solvang
                                        "UPDATE assets SET latitude = 34.615, longitude = -120.080 WHERE asset_id IN ('2018-02-0', '2021-07-1');" // Santa Ynez
                                        "UPDATE assets SET latitude = 34.668, longitude = -120.115 WHERE asset_id = '2024-01-3';" // Los Olivos
                                        "UPDATE assets SET latitude = 37.335, longitude = -121.890 WHERE asset_id = '2025-01-0';"); // San Jose
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        chitra::TownNames *towns = ui.backend->townNames();
        QSignalSpy wereNamed(towns, &chitra::TownNames::changed);
        towns->setDelay(0);
        towns->consider();
        QTRY_VERIFY_WITH_TIMEOUT(wereNamed.count() == 1 && towns->isIdle(), kWorkerMs);

        // What the window shows, from the top: headings, and the photos of each row from the left.
        QQuickItem *list = named(ui.root, "gridList");
        QVERIFY(list);
        const auto shown = [&] {
            struct Seen {
                QPointF at;
                QString what;
            };
            QVector<Seen> seen;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (!item->isVisible())
                    return;
                if (item->property("headerLabel").isValid() && item->property("isHeader").toBool())
                    seen.append({item->mapToItem(list, QPointF()), '[' + item->property("headerLabel").toString() + ']'});
                const QString key = item->property("compositeKey").toString();
                if (item->property("flatIdx").isValid() && !key.isEmpty())
                    seen.append({item->mapToItem(list, QPointF()), key.section('|', 1)});
                for (QQuickItem *child : item->childItems())
                    walk(child);
            };
            for (int row = 0; row < list->property("count").toInt(); ++row) { // not the rows the view keeps to use again
                QQuickItem *item = nullptr;
                QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, item), Q_ARG(int, row));
                if (item)
                    walk(item);
            }
            std::sort(seen.begin(), seen.end(), [](const Seen &a, const Seen &b) { return a.at.y() != b.at.y() ? a.at.y() < b.at.y() : a.at.x() < b.at.x(); });
            QStringList out;
            for (const Seen &one : std::as_const(seen))
                out << one.what;
            return out.join(' ');
        };
        const auto tile = [&](const QString &id) {
            return findItem(list, [&](QQuickItem *item) { return item->isVisible() && item->property("flatIdx").isValid() && item->property("compositeKey").toString() == "icloud|" + id; });
        };
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchInput"), kWorkerMs);
        typeText(ui.window, "solvang");
        pressKey(ui.window, Qt::Key_Return);
        const QString days = ui.backend->rowModel()->dayLabel(20190315);
        QTRY_COMPARE_WITH_TIMEOUT(shown(), '[' + days + "] 2019-03-0 2019-03-1 2019-03-2 [Near Solvang] 2021-07-1 2018-02-0 2024-01-3", kWorkerMs);
        QTRY_VERIFY(named(ui.root, "photoCountLabel"));
        QVERIFY(named(ui.root, "photoCountLabel")->property("text").toString().startsWith("6 "));
        // Their pictures too: the town's are red, the others green.
        QTRY_COMPARE(colorAt(ui, tile("2019-03-2")), QString("#d02040"));
        QTRY_COMPARE(colorAt(ui, tile("2021-07-1")), QString("#208050"));

        // The keyboard and the viewer go over the heading.
        click(ui.window, tile("2019-03-2"));
        QTRY_COMPARE(ui.backend->focusedIndex(), 2);
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->focusedIndex(), 3);
        pressKey(ui.window, Qt::Key_Left);
        QTRY_COMPARE(ui.backend->focusedIndex(), 2);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        const auto open = [&] { return ui.backend->viewerAssetAt(ui.backend->viewerIndex()).value("assetId").toString(); };
        QCOMPARE(open(), QString("2019-03-2"));
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(open(), QString("2021-07-1"));
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(open(), QString("2018-02-0"));
        pressKey(ui.window, Qt::Key_Left);
        QTRY_COMPARE(open(), QString("2021-07-1"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QCOMPARE(ui.backend->focusedIndex(), 3);

        // Dense, the heading is the only one, below a row the town's photos don't fill.
        pressChar(ui.window, '4');
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QString("2019-03-0 2019-03-1 2019-03-2 [Near Solvang] 2021-07-1 2018-02-0 2024-01-3"), kWorkerMs);
        pressChar(ui.window, '3');
        QTRY_VERIFY(shown().startsWith('['));

        // Out of the search, and to a town that no photo is named after.
        for (int i = 0; i < 3 && ui.backend->totalCount() != 648; ++i) {
            pressKey(ui.window, Qt::Key_Escape);
            settle(ui.window);
        }
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(suggestions(ui)->isReady(), kWorkerMs);
        typeText(ui.window, "buel");
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchShelfTile_place_0"), kWorkerMs);
        QTRY_VERIFY2(accessibleName(named(ui.root, "searchShelfTile_place_0")).startsWith("Near Buellton"),
                     qPrintable(accessibleName(named(ui.root, "searchShelfTile_place_0"))));
        settle(ui.window);
        click(ui.window, named(ui.root, "searchShelfTile_place_0"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("place:Near Buellton"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QString("[Near Buellton] 2019-03-0 2019-03-1 2019-03-2 2024-01-3 2021-07-1 2018-02-0"), kWorkerMs);
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString()); // the word is the chip now
        // The top row has all of them, and nothing is drawn below it.
        const QRectF last = sceneRect(tile("2018-02-0"));
        ui.window->update();
        const QImage frame = grabScene(ui.window);
        const auto below = [&](const QRectF &rect) {
            return frame.pixelColor((QPointF(rect.center().x(), rect.center().y() + 1.5 * rect.height()) * frame.devicePixelRatio()).toPoint()).name();
        };
        QCOMPARE(below(sceneRect(tile("2019-03-0"))), below(last));
        QVERIFY(below(last) != QString("#208050") && below(last) != QString("#d02040"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS_IN_PARTS(SearchShelfUiTests, 2)

#include "ui_tests_searchshelf.moc"
