// Click-through UI tests: the shelf under the search field and the date picker (#697). Run with
// `chitra_ui_tests SearchShelfUiTests [testFunction...]`.
#include "ui_test_support.h"
#include "searchcontroller.h"
#include "searchsuggestions.h"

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
            // Places come with the library's names, which may be read after the first lists.
            QTRY_VERIFY_WITH_TIMEOUT(!suggestions(ui)->property("places").toList().isEmpty(), kWorkerMs);
            settle(ui.window);
        }();
        return QTest::currentTestFailed() ? nullptr : shelf;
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

private slots:
    // Focusing the field opens the shelf under the bar; the photos move down by its height and nothing covers
    // them. Esc closes it and keeps what is typed, the next Esc is the field's; a click into the photos closes it.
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
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        const QRectF shelfRect = sceneRect(shelf);
        QCOMPARE(shelfRect.height(), 104.0);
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

        // Esc closes it, and keeps the field and what is typed; the next is the field's.
        pressKey(ui.window, Qt::Key_Escape);
        settle(ui.window);
        QVERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        QCOMPARE(sceneRect(area).top(), top);
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("tho"));
        QVERIFY(!suggestions(ui)->isActive()); // nothing is counted for a shelf that isn't there
        typeText(ui.window, "m"); // a keystroke opens it again
        QTRY_VERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(named(ui.root, "searchInput")->property("text").toString().isEmpty());
        QVERIFY(!named(ui.root, "searchInput")->hasActiveFocus());

        // A click into the photos closes it.
        QVERIFY(openShelf(ui));
        click(ui.window, ui.visibleTile("icloud|2026-12-3"));
        settle(ui.window);
        QVERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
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

        // The answer to a pick leaves the keyboard in the field, also when Esc closed the shelf before it came.
        worker.holdIndex(true);
        click(ui.window, jefferson);
        QVERIFY(ui.backend->search()->isRunning());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, person:Thomas Jefferson"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2019-03-0", "2019-03-1"}), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        settle(ui.window);
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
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
        QCOMPARE(sceneRect(shelf).height(), 126.0);
        QCOMPARE(sceneRect(named(ui.root, "gridArea")).top(), sceneRect(shelf).bottom());
        QVERIFY(sceneRect(shelf).bottom() > shelfBottom);
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus()); // a click leaves the keyboard where it was
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20261201") && inViewport(named(pictures, "searchDatesPicture_20261201"), pictures));

        // The wheel: up to older months, down again.
        const qreal newest = pictures->property("contentX").toReal();
        wheel(ui.window, pictures, 120);
        QVERIFY(pictures->property("contentX").toReal() < newest);
        wheel(ui.window, pictures, -120);
        QCOMPARE(pictures->property("contentX").toReal(), newest);

        // A drag from December 2025 to January 2026, scrolled into sight.
        QQuickItem *december = nullptr, *january = nullptr;
        for (int i = 0; i < 12; ++i) {
            december = named(pictures, "searchDatesPicture_20251201");
            january = named(pictures, "searchDatesPicture_20260101");
            if (december && january && inViewport(december, pictures) && inViewport(january, pictures))
                break;
            wheel(ui.window, pictures, 120);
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
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:December 2025 \u2013 January 2026"), kWorkerMs);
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
            wheel(ui.window, pictures, 120);
            QTRY_VERIFY((november = named(pictures, "searchDatesPicture_20251101")) && inViewport(november, pictures));
        }
        click(ui.window, november, Qt::ShiftModifier);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:November 2025 \u2013 January 2026"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 18, kWorkerMs);

        // A click on a month: its days, and that month alone.
        click(ui.window, named(pictures, "searchDatesPicture_20251201"));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:December 2025"), kWorkerMs);
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20251215"));
        QCOMPARE(pictures->property("count").toInt(), 1); // the one day of December with photos
        QCOMPARE(accessibleName(named(pictures, "searchDatesPicture_20251215")), QString("Dec 15, 6 photos"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 6, kWorkerMs);

        // Clicking the date chip in the field opens the picker on it again, after Esc left it.
        pressKey(ui.window, Qt::Key_Escape); // days to months
        pressKey(ui.window, Qt::Key_Escape); // months to the tiles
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
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:March 2019 \u2013 June 2019"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 24, kWorkerMs);
        QVERIFY(shownIds(ui).first() == "2019-03-0" && shownIds(ui).last() == "2019-06-5");
        // The row shows those months.
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20190301") && inViewport(named(pictures, "searchDatesPicture_20190301"), pictures));

        // Its end, dragged back by two months.
        settle(ui.window);
        drag(timeline->mapToScene(QPointF(18 * step - 1, 8)).toPoint(), at(15));
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("date:March 2019 \u2013 April 2019"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 12, kWorkerMs);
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
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, date:May 2020 \u2013 December 2025"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shownIds(ui), (QStringList{"2020-05-0", "2025-12-0"}), kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chipsOf(ui), QString("person:John Adams, date:May 2020"), kWorkerMs);
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20200515"));
        pressKey(ui.window, Qt::Key_Escape); // to the months
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20200501"));
        QCOMPARE(pictures->property("currentIndex").toInt(), 1);
        QVERIFY(keys->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape); // to the tiles, on Dates…
        QVERIFY(tiles->hasActiveFocus());
        QCOMPARE(shelf->property("currentTile").toInt(), shelf->property("tiles").toList().size() - 1);
        pressKey(ui.window, Qt::Key_Escape); // to the field
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        QVERIFY(named(ui.root, "searchShelfLoader")->isVisible());
        pressKey(ui.window, Qt::Key_Escape); // the shelf closes
        QVERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down); // and opens again
        QTRY_VERIFY(tiles->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Up);
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A search of two chips comes back as a recent search, which picks it again, and goes with Delete or its menu.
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
        QVERIFY(!tilesShown(ui).contains("recent")); // not with chips in the field

        // Delete on a focused recent search, and Remove from its menu.
        pressKey(ui.window, Qt::Key_Escape);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QVERIFY(openShelf(ui));
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Delete);
        QCOMPARE(suggestions(ui)->recents().size(), 1);
        QCOMPARE(suggestions(ui)->recents().first().toMap().value("label").toString(), QString("Japan and Canada")); // John's went: picked again, it was the newest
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

    // As many tiles as fit: the first of every kind before a second of any, people first after that.
    void tilesFillTheWidth() {
        UiHarness ui;
        QVERIFY(ui.init("shelf-width", "en", false, seedShelfCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        seedFaces(worker);
        QVERIFY(openShelf(ui));
        int shownCount = 0;
        const auto check = [&](int minimum) {
            const QStringList shown = tilesShown(ui);
            shownCount = int(shown.size());
            QVERIFY2(shown.size() >= minimum, qPrintable(shown.join(' ')));
            for (const QString &kind : {QStringLiteral("person"), QStringLiteral("place"), QStringLiteral("year"), QStringLiteral("dates")})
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
            QCOMPARE(kinds, (QStringList{"person", "place", "year", "dates"}));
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
        click(ui.window, dates);
        auto *pictures = named(ui.root, "searchDatesPictures");
        QTRY_VERIFY(pictures->isVisible());
        QTRY_VERIFY(named(pictures, "searchDatesPicture_20261201") && inViewport(named(pictures, "searchDatesPicture_20261201"), pictures));
        settle(ui.window);
        // The newest month is the leftmost: the row runs right to left.
        auto *november = named(pictures, "searchDatesPicture_20261101");
        QVERIFY(november && sceneRect(november).left() > sceneRect(named(pictures, "searchDatesPicture_20261201")).right());
        QVERIFY(sceneRect(named(ui.root, "searchDatesBack")).left() > sceneRect(pictures).right());
        ui.snapshot("rtl");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS(SearchShelfUiTests)

#include "ui_tests_searchshelf.moc"
