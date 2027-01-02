// Click-through UI tests: search. Run with `chitra_ui_tests SearchUiTests [testFunction...]`.
#include "albumpicker.h"
#include "source_dir.h"
#include "ui_test_support.h"
#include "recorder.h"
#include "recordprobe.h"
#include "autoindex.h"
#include "indexjob.h"
#include "infopanel.h"
#include "peoplecontroller.h"
#include "searchcontroller.h"
#include "searchsuggestions.h"

class SearchUiTests : public UiTestBase {
    Q_OBJECT

    static QColor pixelAt(UiHarness &ui, QQuickItem *item, const QPointF &at) {
        ui.window->update();
        const QImage frame = grabScene(ui.window);
        const QPoint px = (item->mapToScene(at) * frame.devicePixelRatio()).toPoint();
        return frame.rect().contains(px) ? frame.pixelColor(px) : QColor();
    }
    static QColor middleOf(UiHarness &ui, const QString &key) {
        auto *tile = ui.visibleTile(key);
        return tile ? pixelAt(ui, tile, {tile->width() / 2, tile->height() / 2}) : QColor();
    }
    // The ring is drawn around this photo.
    static bool ringed(UiHarness &ui, const QString &key) {
        auto *tile = ui.visibleTile(key);
        return tile && pixelAt(ui, tile, {1, tile->height() / 2}) == ui.theme->property("accent").value<QColor>();
    }
    static qreal waited(const UiHarness &ui) { return ui.window->property("searchWait").toReal(); }
    static QStringList shownKeys(const UiHarness &ui) {
        QStringList keys;
        for (int i = 0; i < ui.backend->rowModel()->totalAssets(); ++i)
            keys << ui.backend->rowModel()->compositeKeyAt(i);
        return keys;
    }
    static QString textOf(UiHarness &ui, const char *name) {
        auto *item = named(ui.root, name);
        return item && item->isVisible() ? item->property("text").toString() : QString();
    }

private slots:
    // #573: what a search found goes into an album as any selection does.
    void searchResultsGoIntoAnAlbum() {
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("search-album", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES"
                                        " ('icloud', 'TRIP', 'PrimarySync', 'album', 'Trip');");
        }, script, true));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QTRY_VERIFY(ui.backend->canAlbums());
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2", "2026-12-0", "2018-01-5"});
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs a"); // A is text here
        QVERIFY(ui.backend->albumPicker()->idle());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 3, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 3);
        pressChar(ui.window, 'a');
        QTRY_VERIFY(named(ui.root, "albumPickerFilter") && named(ui.root, "albumPickerFilter")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Return);
        const QString log = ui.dir.filePath("upload.commands");
        QTRY_VERIFY(QFile::exists(log) && fixtures::readFile(log).endsWith('\n'));
        QTRY_VERIFY(ui.backend->albumPicker()->idle());
        const QList<QByteArray> lines = fixtures::readFile(log).trimmed().split('\n');
        QCOMPARE(lines.size(), 1);
        const QJsonObject sent = QJsonDocument::fromJson(lines.first()).object();
        QCOMPARE(sent.value("cmd").toString(), QString("album_add"));
        QCOMPARE(sent.value("album_id").toString(), QString("TRIP"));
        QCOMPARE(sent.value("asset_ids").toVariant().toStringList(), (QStringList{"2019-03-2", "2026-12-0", "2018-01-5"}));
        QCOMPARE(ui.backend->activeView(), QString("search")); // still at the results
    }

    // #465: "/" and Enter search; the grid stays until the photos are here, then shows them best
    // first, and Escape goes back to the place the search began at.
    void searchShowsRankedPhotosAndEscapeReturns() {
        UiHarness ui;
        QVERIFY(ui.init("search-ranked", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2", "2026-12-0", "2018-01-5"});
        worker.hold(true);
        auto *grid = named(ui.root, "gridList");
        auto *count = named(ui.root, "photoCountLabel");
        auto *rail = named(ui.root, "scrubberRail");
        QTRY_VERIFY_WITH_TIMEOUT(rail->isVisible(), kWorkerMs);
        auto *loader = named(ui.root, "searchFieldLoader");
        QVERIFY(!loader->property("active").toBool()); // nothing of it is loaded until it's used
        QVERIFY(!ui.backend->findChild<chitra::SearchController *>());
        QVERIFY(!ui.backend->findChild<chitra::PeopleController *>());

        ui.backend->setFocusedIndex(300);
        QVERIFY(QMetaObject::invokeMethod(grid, "positionViewAtIndex", Q_ARG(int, ui.backend->rowModel()->rowForAssetIndex(300)), Q_ARG(int, 0)));
        QTRY_VERIFY_WITH_TIMEOUT(grid->property("contentY").toReal() > 1000, kWorkerMs);
        QTest::qWait(200); // the grid has told where it is (viewportPrioTimer)
        settle(ui.window);
        const qreal before = grid->property("contentY").toReal();
        const auto topRow = [&] {
            int row = -1;
            QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row), Q_ARG(qreal, 5.0),
                                      Q_ARG(qreal, grid->property("contentY").toReal() + 1));
            return row;
        };
        const int top = topRow();
        QVERIFY(top > 0);

        pressChar(ui.window, '/');
        auto *input = named(ui.root, "searchInput");
        QVERIFY(input && input->hasActiveFocus());
        typeText(ui.window, "quiet dogs"); // Q and D are shortcuts elsewhere
        QCOMPARE(input->property("text").toString(), QString("quiet dogs"));
        QCOMPARE(worker.asked().size(), 0); // not while typing
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        QVERIFY(ui.window->property("searchRunning").toBool());
        QCOMPARE(grid->property("contentY").toReal(), before);
        QCOMPARE(ui.backend->totalCount(), 648);
        QCOMPARE(ui.backend->activeView(), QString("all"));

        const auto edges = [&] { // where the photos start, and the field ends
            auto *box = named(ui.root, "searchBox");
            return QPointF(box->mapToScene(QPointF(box->width(), 0)).x(), named(ui.root, "gridArea")->mapToScene(QPointF()).y());
        };
        const QPointF edgesBefore = edges();
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-2"), kWorkerMs);
        settle(ui.window);
        const QStringList order{"icloud|2019-03-2", "icloud|2026-12-0", "icloud|2018-01-5"};
        qreal x = -1;
        for (const QString &key : order) { // left to right, in one row without day headers
            auto *tile = ui.visibleTile(key);
            QVERIFY2(tile, qPrintable(key));
            QVERIFY(tile->mapToScene(QPointF()).x() > x);
            QCOMPARE(tile->mapToScene(QPointF()).y(), ui.visibleTile(order.first())->mapToScene(QPointF()).y());
            x = tile->mapToScene(QPointF()).x();
        }
        QVERIFY(!rail->isVisible());
        QCOMPARE(count->property("text").toString(), QString("3 items"));
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Search"));
        // Nothing to switch between, and nothing moves for it.
        auto *switcher = named(ui.root, "granularitySwitcher");
        QVERIFY(switcher && !switcher->isVisible());
        QCOMPARE(edges(), edgesBefore);
        QVERIFY(!input->hasActiveFocus()); // the keys are the grid's now
        ui.snapshot("results");
        pressChar(ui.window, '1');
        QCOMPARE(ui.backend->gridGranularity(), QString("all"));

        // The viewer steps in the order shown, and its Escape comes back to the results.
        click(ui.window, ui.visibleTile(order.first()));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerOpen(), kWorkerMs);
        pressChar(ui.window, '/'); // not here
        QVERIFY(!input->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->viewerAsset().value("compositeKey").toString(), order[1], kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerOpen(), kWorkerMs);
        QCOMPARE(ui.backend->activeView(), QString("search"));

        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        QCOMPARE(ui.backend->focusedIndex(), 300);
        QVERIFY(input->property("text").toString().isEmpty());
        QTest::qWait(200);
        QVERIFY2(top - topRow() == 0 || top - topRow() == 1, // the day's heading shows with its first row
                 qPrintable(QStringLiteral("%1, was %2").arg(topRow()).arg(top)));
        QTRY_VERIFY_WITH_TIMEOUT(rail->isVisible(), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #994: with the switch on, the photos wait for the check of the best ones. Those it confirms come first under a
    // heading, then the others, each with a stop. Escape meanwhile stays where one is.
    void checkedMatchesAreTwoGroups_data() {
        QTest::addColumn<QString>("style");
        QTest::newRow("fisheye") << "fisheye";
        QTest::newRow("heatmap") << "heatmap"; // without years it has nothing to show
    }
    void checkedMatchesAreTwoGroups() {
        QFETCH(QString, style);
        UiHarness ui;
        QVERIFY(ui.init("search-checked-" + style, "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        if (style == "heatmap")
            pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), style);
        SearchWorker worker(ui.dir.filePath("data"));
        // Red ones are of March 2019, and not where the search puts them by itself.
        worker.find({"2026-12-0", "2019-03-2", "2018-01-5", "2019-03-4", "2020-05-1"});
        worker.checks({{"likely", QJsonObject{{"icloud:2019-03-2", 0.9}, {"icloud:2019-03-4", 0.8}, {"icloud:2026-12-0", 0.2}}}});
        worker.holdChecks(true);
        ui.backend->search()->setCheckWait(std::chrono::minutes(10));
        ui.backend->search()->setChecking(true);
        auto *rail = named(ui.root, "scrubberRail");
        auto *count = named(ui.root, "photoCountLabel");
        const auto asked = [&](qsizetype checks) {
            return QTest::qWaitFor([&] { return worker.asked().filter("check ").size() == checks; }, kWorkerMs);
        };
        const auto search = [&](const QString &text) {
            pressChar(ui.window, '/');
            pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
            typeText(ui.window, text);
            pressKey(ui.window, Qt::Key_Return);
        };
        search("quiet dogs");
        QVERIFY(asked(1));
        QTRY_COMPARE(count->property("text").toString(), QString("Searching…"));
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(!ui.window->property("searchRunning").toBool());
        QTRY_COMPARE(count->property("text").toString(), QString("648 items"));
        QSignalSpy read(ui.backend->search()->findChild<QProcess *>(), &QProcess::readyReadStandardOutput);
        worker.holdChecks(false);
        QVERIFY(read.wait(kWorkerMs)); // by the app, before this
        settle(ui.window);
        QCOMPARE(ui.backend->activeView(), QString("all"));

        search("loud dogs");
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-2") && ui.visibleTile("icloud|2020-05-1"), kWorkerMs);
        settle(ui.window);
        const auto heading = [&](const QString &text) {
            return findItem(named(ui.root, "gridList"), [&](QQuickItem *item) { return item->isVisible() && item->property("text").toString() == text; });
        };
        auto *best = heading("Best matches"), *more = heading("More matches");
        QVERIFY(best && more);
        const auto tile = [&](const QString &id) { return sceneRect(ui.visibleTile("icloud|" + id)); };
        for (const char *id : {"2019-03-2", "2019-03-4"}) {
            ui.verifyTileRenderedColor(QString("icloud|") + id, isRedPixel, "a confirmed photo");
            QVERIFY(tile(id).top() >= sceneRect(best).bottom() && tile(id).bottom() <= sceneRect(more).top());
        }
        QVERIFY(tile("2019-03-2").left() < tile("2019-03-4").left());
        for (const char *id : {"2026-12-0", "2018-01-5", "2020-05-1"}) {
            ui.verifyTileRenderedColor(QString("icloud|") + id, isGreenPixel, "another photo");
            QVERIFY(tile(id).top() >= sceneRect(more).bottom());
        }
        QCOMPARE(count->property("text").toString(), QString("5 items"));
        QVERIFY(!named(ui.root, "noClearMatchNote")->isVisible());

        // Each has its stop, and nothing else is on the rail.
        QTRY_VERIFY(rail->isVisible() && named(rail, "timelineBest") && named(rail, "timelineMore"));
        auto *first = named(rail, "timelineBest"), *last = named(rail, "timelineMore");
        QVERIFY(inViewport(first, rail) && inViewport(last, rail));
        QVERIFY(sceneRect(first).bottom() <= sceneRect(last).top());
        QVERIFY(!named(rail, "timelinePartial") && !named(rail, "timelineNearby"));
        for (const char *toggle : {"timelineStyleToggle", "heatmapStyleToggle"})
            QVERIFY(!named(rail, toggle) || !named(rail, toggle)->isVisible());
        QCOMPARE(QAccessible::queryAccessibleInterface(first)->text(QAccessible::Name), QString("Best matches, 2 items"));
        QCOMPARE(findItem(last, [](QQuickItem *item) { return item->property("text").isValid(); })->property("text").toString(), QString("More"));
        const auto focused = [&] { return ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()).section('|', 1); };
        click(ui.window, last);
        QTRY_COMPARE(focused(), QString("2026-12-0"));
        click(ui.window, first);
        QTRY_COMPARE(focused(), QString("2019-03-2"));
        named(ui.root, "gridList")->forceActiveFocus();
        for (const auto &[key, id] : {std::pair{']', "2026-12-0"}, {'[', "2019-03-2"}}) {
            pressChar(ui.window, key);
            QTRY_COMPARE(focused(), QString(id));
        }

        // The keys go from one group to the other, and a range across them has what is shown between its ends.
        for (const auto &[key, id] : {std::pair{Qt::Key_Down, "2026-12-0"}, {Qt::Key_Up, "2019-03-2"}, {Qt::Key_Right, "2019-03-4"},
                                      {Qt::Key_Right, "2026-12-0"}, {Qt::Key_Left, "2019-03-4"}}) {
            pressKey(ui.window, key);
            QTRY_COMPARE(focused(), QString(id));
        }
        click(ui.window, ui.visibleTile("icloud|2019-03-4"), Qt::ControlModifier);
        click(ui.window, ui.visibleTile("icloud|2018-01-5"), Qt::ShiftModifier);
        QStringList selected;
        for (int i = 0; i < 5; ++i) {
            if (ui.backend->isSelected(i))
                selected << ui.backend->rowModel()->compositeKeyAt(i).section('|', 1);
        }
        QCOMPARE(selected, (QStringList{"2019-03-4", "2026-12-0", "2018-01-5"}));
        QVERIFY(ui.snapshot("groups"));
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->selectedCount(), 0);
        QCOMPARE(ui.backend->activeView(), QString("search"));

        click(ui.window, ui.visibleTile("icloud|2018-01-5"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerOpen(), kWorkerMs);
        const auto viewed = [&] { return ui.backend->viewerAsset().value("compositeKey").toString(); };
        QCOMPARE(viewed(), QString("icloud|2018-01-5"));
        for (const char *id : {"icloud|2026-12-0", "icloud|2019-03-4"}) {
            pressKey(ui.window, Qt::Key_Left);
            QTRY_COMPARE_WITH_TIMEOUT(viewed(), QString(id), kWorkerMs);
        }
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerOpen(), kWorkerMs);

        // Nothing confirmed: as they were found, and it says so.
        QJsonObject unlikely;
        for (const char *id : {"2026-12-0", "2019-03-2", "2018-01-5", "2019-03-4", "2020-05-1"})
            unlikely.insert(QString("icloud:") + id, 0.1);
        worker.checks({{"likely", unlikely}});
        search("unicorns");
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->rowModel()->compositeKeyAt(0), QString("icloud|2026-12-0"), kWorkerMs);
        QTRY_VERIFY(named(ui.root, "noClearMatchNote")->isVisible());
        settle(ui.window);
        QVERIFY(!heading("Best matches") && !heading("More matches"));
        QVERIFY(!rail->isVisible());
        QVERIFY(tile("2026-12-0").left() < tile("2019-03-2").left() && tile("2019-03-2").left() < tile("2018-01-5").left());
        QVERIFY(sceneRect(named(ui.root, "noClearMatchNote")).bottom() <= tile("2026-12-0").top());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #994: more photos match than are shown. "Best 200 matches" says so of a list without the group of that name.
    void checkedMatchesAreCounted() {
        UiHarness ui;
        QVERIFY(ui.init("search-checked-count", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QStringList found;
        QList<double> scores;
        QJsonObject unlikely;
        for (int i = 0; i < 210; ++i) {
            found << ui.backend->rowModel()->compositeKeyAt(i).section('|', 1);
            scores << 0.9 - 0.001 * i;
            unlikely.insert("icloud:" + found.last(), 0.1);
        }
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find(found, scores);
        chitra::SearchController *search = ui.backend->search();
        search->setCheckWait(std::chrono::minutes(10));
        search->setChecking(true);
        auto *count = named(ui.root, "photoCountLabel"), *note = named(ui.root, "noClearMatchNote");
        QJsonObject one = unlikely;
        one.insert("icloud:2026-10-0", 0.9);
        for (const auto &[text, check, first, said, unclear] : {
                 std::tuple{"dogs", QJsonObject{{"likely", one}}, "2026-10-0", "200 items", false},
                 {"cats", QJsonObject{{"likely", unlikely}}, "2026-12-0", "Best 200 matches", true},
                 {"birds", QJsonObject{{"likely", QJsonObject{}}}, "2026-12-0", "Best 200 matches", false},
                 {"fish", QJsonObject{{"die", true}}, "2026-12-0", "Best 200 matches", false}}) {
            worker.checks(check);
            pressChar(ui.window, '/');
            pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
            typeText(ui.window, text);
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY_WITH_TIMEOUT(ui.backend->activeView() == "search" && search->text() == text && !search->isRunning(), kWorkerMs);
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->rowModel()->compositeKeyAt(0), QString("icloud|") + first, kWorkerMs);
            QCOMPARE(ui.backend->totalCount(), 200);
            QTRY_COMPARE(count->property("text").toString(), QString(said));
            QTRY_COMPARE(note->isVisible(), unclear);
            QVERIFY(!worker.asked().filter(QStringLiteral("check ") + text).isEmpty());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #475: photos that don't score as matches for a description aren't shown.
    void searchByDescriptionLeavesOutWeakScores() {
        UiHarness ui;
        QVERIFY(ui.init("search-floor", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        const QStringList found{"2019-03-2", "2026-12-0", "2018-01-5"};
        worker.find(found, {0.12, 0.09, 0.08});
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-2") && ui.visibleTile("icloud|2026-12-0"), kWorkerMs);
        QCOMPARE(ui.backend->totalCount(), 2);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(0), QString("icloud|2019-03-2"));
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(1), QString("icloud|2026-12-0"));
        QCOMPARE(named(ui.root, "photoCountLabel")->property("text").toString(), QString("2 items"));

        worker.find(found, {0.08, 0.05, 0.01});
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        typeText(ui.window, "unicorns");
        pressKey(ui.window, Qt::Key_Return);
        QQuickItem *title = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((title = named(ui.root, "searchStateTitle")) && title->isVisible(), kWorkerMs);
        QCOMPARE(title->property("text").toString(), QString("No photos match"));
        QCOMPARE(ui.backend->totalCount(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Escape stops the first search also once a click has taken the keyboard out of the field.
    void searchIsStoppedByEscapeFromTheGrid() {
        UiHarness ui;
        QVERIFY(ui.init("search-stop", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2"});
        worker.hold(true);
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        click(ui.window, ui.visibleTile("icloud|2026-12-1"));
        QVERIFY(!named(ui.root, "searchInput")->hasActiveFocus());
        QVERIFY(ui.backend->search()->isRunning());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(!ui.backend->search()->isRunning());
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(worker.answered(), 1, kWorkerMs);
        QTest::qWait(50); // time enough to show what nobody waits for any more
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        QVERIFY(named(ui.root, "searchInput")->property("text").toString().isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #911: an answer that comes at once changes nothing before the photos.
    void aQuickSearchNeverStepsBack() {
        UiHarness ui;
        QVERIFY(ui.init("search-quick", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->setProperty("searchWaitDelayMs", 60 * 60 * 1000); // any answer is quick
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2"});
        worker.hold(true);
        QSignalSpy waits(ui.window, SIGNAL(searchWaitChanged()));
        QVERIFY(waits.isValid());
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        QTest::qWait(50);
        QVERIFY(ui.window->property("searchRunning").toBool());
        QCOMPARE(textOf(ui, "photoCountLabel"), QString("648 items"));
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(shownKeys(ui), QStringList{"icloud|2019-03-2"}, kWorkerMs);
        ui.window->setProperty("searchWaitDelayMs", 1); // nothing is still counting
        QTest::qWait(50);
        QCOMPARE(waits.size(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #911: the cards of Years dim and wait too, at once where the desktop has no animations.
    void aSlowSearchDimsTheYears() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        ui.desktopAnimations = false;
        QVERIFY(ui.init("search-slow-years", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QTRY_VERIFY(!ui.theme->property("animations").toBool());
        ui.window->setProperty("searchWaitDelayMs", 1);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2"});
        pressChar(ui.window, '1');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        QQuickItem *card = nullptr;
        QTRY_VERIFY((card = named(ui.root, "yearCard_2026")) && card->isVisible());
        worker.hold(true);
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(waited(ui) > 0, kWorkerMs);
        QCOMPARE(waited(ui), 1.);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        auto *veil = named(ui.root, "searchWaitVeil");
        QVERIFY(veil->isVisible() && veil->mapRectToScene(veil->boundingRect()).contains(card->mapToScene(QPointF(card->width() / 2, 20))));
        click(ui.window, card);
        settle(ui.window);
        QCOMPARE(ui.backend->gridGranularity(), QString("years"));
        QVERIFY(ui.backend->search()->isRunning());
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(waited(ui), 0.);
        click(ui.window, card);
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #911: while a search takes its time the photos of before are dimmed and take no clicks and no keys, but scroll;
    // its photos, their count and the brightness come in one turn.
    void aSlowSearchDimsThePhotosAndKeepsThemFromActing() {
        UiHarness ui;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("search-slow", "en", false, seedMultiYearCatalog, script, true));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QTRY_VERIFY(ui.backend->canFavorite() && ui.backend->canDelete());
        ui.window->setProperty("searchWaitDelayMs", 1);
        ui.window->setProperty("shelfSlideMs", 0);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2", "2026-12-0", "2018-01-5"});
        const QString photo = "icloud|2026-12-1", other = "icloud|2026-12-3";
        click(ui.window, ui.visibleTile(photo));
        QTest::mouseMove(ui.window, QPoint(2, 2));
        QTRY_COMPARE(middleOf(ui, photo).name(), QString("#208050"));
        QVERIFY(ringed(ui, photo));
        QVERIFY(ui.backend->favoriteTarget().value("enabled").toBool() && ui.backend->deleteTarget().value("enabled").toBool());
        const int focused = ui.backend->focusedIndex();

        worker.hold(true);
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(waited(ui), 1., kWorkerMs);
        QTRY_VERIFY(!named(ui.root, "searchShelfLoader")->isVisible());
        settle(ui.window);
        const QColor paper = ui.theme->property("background").value<QColor>(), seen = middleOf(ui, photo), was("#208050");
        for (const auto part : {&QColor::red, &QColor::green, &QColor::blue}) {
            const int want = qRound((was.*part)() * 0.4 + (paper.*part)() * 0.6);
            QVERIFY2(qAbs((seen.*part)() - want) <= 3, qPrintable(seen.name()));
        }
        QCOMPARE(textOf(ui, "photoCountLabel"), QString("Searching\u2026"));
        QVERIFY(named(ui.root, "searchIcon")->property("running").toBool());
        QVERIFY(!ringed(ui, photo));
        auto *veil = named(ui.root, "searchWaitVeil"), *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail->isVisible() && veil->mapRectToScene(veil->boundingRect()).contains(sceneRect(rail)));
        ui.snapshot("waiting");

        auto *dialog = ui.window->findChild<QObject *>("deleteDialog");
        auto *menu = ui.window->findChild<QObject *>("photoContextMenu");
        QVERIFY(dialog);
        const auto untouched = [&] {
            return ui.backend->focusedIndex() == focused && ui.backend->selectedCount() == 0 && !ui.backend->viewerOpen()
                && !ui.backend->info()->isOpen() && !dialog->property("visible").toBool() && (!menu || !menu->property("opened").toBool())
                && !ui.backend->slideshowRunning() && ui.backend->activeView() == "all" && ui.backend->search()->isRunning();
        };
        auto *tile = ui.visibleTile(other);
        click(ui.window, tile);
        QVERIFY(untouched());
        click(ui.window, tile, Qt::ControlModifier);
        QVERIFY(untouched());
        doubleClick(ui.window, tile);
        QVERIFY(untouched());
        rightClick(ui.window, tile);
        QVERIFY(untouched());
        QVERIFY(!named(ui.root, "tileSelectTick")); // nor does one offer itself
        for (const char key : {'F', 'I', 'X', 'A', 'L', 'J', 'G', ' '}) {
            pressChar(ui.window, key);
            QVERIFY2(untouched(), qPrintable(QString(QChar(key))));
        }
        for (const Qt::Key key : {Qt::Key_Delete, Qt::Key_Return, Qt::Key_Right, Qt::Key_Down, Qt::Key_End, Qt::Key_Menu}) {
            pressKey(ui.window, key);
            QVERIFY2(untouched(), qPrintable(QKeySequence(key).toString()));
        }
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        pressChar(ui.window, 'S', Qt::ShiftModifier);
        click(ui.window, named(ui.root, "gridInfoButton"));
        QVERIFY(untouched());
        QVERIFY(!QFile::exists(ui.dir.filePath("favorite.commands")));
        auto *grid = named(ui.root, "gridList");
        const qreal top = grid->property("contentY").toReal();
        wheel(ui.window, grid, -240);
        QTRY_VERIFY(grid->property("contentY").toReal() > top + 20);
        QVERIFY(untouched());

        // Other words while it runs: the photos don't light up in between.
        QSignalSpy waits(ui.window, SIGNAL(searchWaitChanged())), runs(ui.window, SIGNAL(searchRunningChanged()));
        pressChar(ui.window, '/');
        typeText(ui.window, " outside");
        pressKey(ui.window, Qt::Key_Return);
        QTest::qWait(50);
        QCOMPARE(waits.size() + runs.size(), 0);
        QCOMPARE(waited(ui), 1.);

        // Whatever is drawn is one or the other.
        QStringList mixed;
        int after = 0;
        const auto frames = connect(ui.window, &QQuickWindow::afterAnimating, ui.window, [&] {
            const bool found = ui.backend->rowModel()->totalAssets() == 3, dimmed = waited(ui) > 0;
            const bool counted = named(ui.root, "photoCountLabel")->property("text").toString() == "3 items";
            after += found;
            if (found == dimmed || found != counted)
                mixed << QStringLiteral("found %1, dimmed %2, counted %3").arg(found).arg(dimmed).arg(counted);
        });
        worker.hold(false);
        QTRY_VERIFY_WITH_TIMEOUT(after > 0, kWorkerMs);
        disconnect(frames);
        QVERIFY2(mixed.isEmpty(), qPrintable(mixed.join('\n')));
        QCOMPARE(shownKeys(ui), (QStringList{"icloud|2019-03-2", "icloud|2026-12-0", "icloud|2018-01-5"}));
        QTRY_COMPARE(middleOf(ui, "icloud|2019-03-2").name(), QString("#d02040"));
        QVERIFY(ringed(ui, "icloud|2019-03-2")); // Enter took the keys to the photos
        QCOMPARE(waited(ui), 0.);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #911: a person opened from People is a search too: the faces step back, and another one waits.
    void openingAPersonDimsPeople() {
        UiHarness ui;
        QVERIFY(ui.init("search-slow-person", "en", false, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->setProperty("searchWaitDelayMs", 1);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts());
        worker.faces("p-washington", {"2018-01-5", "2026-12-0"});
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "person_p-washington"), kWorkerMs);
        settle(ui.window);
        QTRY_COMPARE(waited(ui), 0.);
        worker.holdIndex(true);
        QVERIFY(QMetaObject::invokeMethod(ui.window->property("activePeopleView").value<QObject *>(), "personOpened",
                                          Q_ARG(QString, "p-washington"), Q_ARG(QString, "George Washington")));
        QTRY_COMPARE_WITH_TIMEOUT(waited(ui), 1., kWorkerMs);
        auto *veil = named(ui.root, "searchWaitVeil");
        QVERIFY(veil->isVisible() && veil->size() == named(ui.root, "peopleLoader")->size());
        // None of it acts: another person clicked, or gone to and opened by key.
        auto *faces = named(ui.root, "peopleGrid");
        const int current = faces->property("currentIndex").toInt();
        auto *another = findItem(faces, [&](QQuickItem *item) {
            return item->isVisible() && item->objectName().startsWith("person_") && item->property("index").toInt() == current + 1;
        });
        QVERIFY(another);
        click(ui.window, another);
        QCOMPARE(faces->property("currentIndex").toInt(), current);
        for (const Qt::Key key : {Qt::Key_Right, Qt::Key_End, Qt::Key_Return}) {
            pressKey(ui.window, key);
            QCOMPARE(faces->property("currentIndex").toInt(), current);
        }
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(shownKeys(ui), (QStringList{"icloud|2026-12-0", "icloud|2018-01-5"}), kWorkerMs);
        QCOMPARE(waited(ui), 0.);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #879: the photos have the keyboard as they make way for People, or for an album with nothing in it.
    void photosWithTheFocusMakeWay() {
        UiHarness ui;
        const auto seed = [](const QString &data, const QString &root) {
            return seedPeopleCatalog(data, root)
                && execCatalog(data, "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'none', 'album', 'Empty');");
        };
        QVERIFY(ui.init("focused-photos", "en", false, seed));
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts());
        auto *photos = named(ui.root, "gridArea");
        QTRY_VERIFY(photos->activeFocusOnTab());
        photos->forceActiveFocus(Qt::TabFocusReason);
        ui.backend->openAlbum("icloud", "none");
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        settle(ui.window);
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(!photos->hasActiveFocus() && !photos->activeFocusOnTab());
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(!photos->hasActiveFocus());
        ui.backend->setView("all");
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        photos->forceActiveFocus(Qt::TabFocusReason);
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "person_p-washington"), kWorkerMs);
        QTRY_VERIFY(!photos->hasActiveFocus());
        QVERIFY(!photos->activeFocusOnTab());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #911: nothing found from People, whose list had the keyboard: it is back in the field, too.
    void nothingFoundFromPeopleGoesBackToTheField() {
        UiHarness ui;
        QVERIFY(ui.init("search-none-people", "en", false, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts());
        worker.find({});
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "person_p-washington"), kWorkerMs);
        settle(ui.window);
        pressChar(ui.window, '/');
        typeText(ui.window, "unicorns");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(textOf(ui, "searchStateTitle"), QString("No photos match"), kWorkerMs);
        settle(ui.window);
        QTRY_VERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #911: the ring says that keys go to a photo, so there is none while they go to the field.
    void theRingShowsWhereTheKeysGo() {
        UiHarness ui;
        QVERIFY(ui.init("search-ring", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->setProperty("shelfSlideMs", 0);
        ui.backend->info()->setPeekHoldMs(60 * 60 * 1000);
        const QString photo = "icloud|2026-12-2", chosen = "icloud|2026-12-4";
        click(ui.window, ui.visibleTile(chosen), Qt::ControlModifier);
        click(ui.window, ui.visibleTile(photo), Qt::ControlModifier);
        click(ui.window, ui.visibleTile(photo), Qt::ControlModifier); // current, and not selected
        QTest::mouseMove(ui.window, QPoint(2, 2));
        const int focused = ui.backend->focusedIndex();
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(focused), photo);
        QTRY_VERIFY(ringed(ui, photo) && ringed(ui, chosen));

        pressChar(ui.window, '/');
        QTRY_VERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        settle(ui.window);
        QVERIFY(!ringed(ui, photo));
        QVERIFY(!QAccessible::queryAccessibleInterface(ui.visibleTile(photo))->state().focused);
        QVERIFY(ringed(ui, chosen)); // selected photos stay so
        QCOMPARE(ui.backend->focusedIndex(), focused);
        pressChar(ui.window, 'i');
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("i"));
        QVERIFY(!ui.backend->info()->isOpen());

        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(ringed(ui, photo));
        QCOMPARE(ui.backend->focusedIndex(), focused);
        pressKey(ui.window, Qt::Key_Escape); // the selection
        QCOMPARE(ui.backend->selectedCount(), 0);
        pressChar(ui.window, 'i');
        QTRY_VERIFY(ui.backend->info()->isOpen());
        QTRY_COMPARE(ui.backend->info()->property("details").toMap().value("filename").toString(), QString("2026-12-2.png"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #911: Esc while a refined search runs stops that one only.
    void escapeFromARefinementKeepsTheSearchShown() {
        UiHarness ui;
        QVERIFY(ui.init("search-refine-stop", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->setProperty("searchWaitDelayMs", 1);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2018-01-5"});
        pressChar(ui.window, '/');
        typeText(ui.window, "march 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 6, kWorkerMs);
        const QStringList shown = shownKeys(ui);
        const QVariantList chips = ui.backend->search()->chips();
        QCOMPARE(chips.size(), 1);
        QCOMPARE(textOf(ui, "photoCountLabel"), QString("6 items"));

        worker.hold(true);
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(waited(ui), 1., kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->search()->text(), QString("dogs"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(!ui.backend->search()->isRunning());
        QCOMPARE(waited(ui), 0.);
        QCOMPARE(ui.backend->activeView(), QString("search"));
        QCOMPARE(ui.backend->search()->chips(), chips);
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString());
        QCOMPARE(textOf(ui, "photoCountLabel"), QString("6 items"));
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(worker.answered(), 1, kWorkerMs);
        QTest::qWait(50); // time enough to show what nobody waits for any more
        QCOMPARE(shownKeys(ui), shown);
        QTRY_VERIFY(ringed(ui, shown.first()));
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #911: with nothing found the keyboard is back in the field for other words, and one Esc leaves. Enter with nothing
    // changed searches again only where that can help.
    void enterSearchesAgainOnlyWithoutPhotos() {
        UiHarness ui;
        QVERIFY(ui.init("search-again", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({});
        auto *input = [&] {
            pressChar(ui.window, '/');
            return named(ui.root, "searchInput");
        }();
        QVERIFY(input);
        typeText(ui.window, "unicorns");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(textOf(ui, "searchStateTitle"), QString("No photos match"), kWorkerMs);
        QTRY_VERIFY(input->hasActiveFocus());
        QCOMPARE(input->property("selectedText").toString(), QString("unicorns"));
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(ui.hasVisibleLibraryFocus());

        worker.fail("internal", 70);
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(textOf(ui, "searchStateTitle"), QString("Couldn\u2019t search your photos"), kWorkerMs);
        QVERIFY(!input->hasActiveFocus()); // other words are no help
        worker.find({"2019-03-2"});
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shownKeys(ui), QStringList{"icloud|2019-03-2"}, kWorkerMs);

        QSignalSpy runs(ui.backend->search(), &chitra::SearchController::runningChanged);
        pressChar(ui.window, '/');
        QTRY_VERIFY(input->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(ui.hasVisibleLibraryFocus());
        QCOMPARE(runs.size(), 0);
        QTRY_VERIFY(ringed(ui, "icloud|2019-03-2"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #916: "/" over results selects chips and text alike, and what is typed is another search. The arrows, a click and a
    // pick keep them, and Esc brings them back.
    void slashStartsAnotherSearch_data() {
        QTest::addColumn<bool>("described");
        QTest::newRow("chips") << false;
        QTest::newRow("chips and text") << true;
    }

    void slashStartsAnotherSearch() {
        QFETCH(bool, described);
        UiHarness ui;
        QVERIFY(ui.init("search-anew", "en", false, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2", "2019-03-0"});
        worker.faces("p1", {"2019-03-0", "2019-03-2", "2021-07-3"});
        auto *search = ui.backend->search();
        const QString text = described ? "dogs" : "";
        const auto chips = [&] {
            QStringList out;
            for (const QVariant &chip : search->chips())
                out << chip.toMap().value("label").toString();
            return out.join(", ");
        };
        const auto all = [&] { return named(ui.root, "searchFieldLoader")->property("item").value<QQuickItem *>()->property("allSelected").toBool(); };
        const auto chipColor = [&] { return named(ui.root, "searchChip0")->property("color").value<QColor>(); };
        const auto ends = [&] { return QTest::qWaitFor([&] { return ui.backend->activeView() == "search" && !search->isRunning(); }, kWorkerMs); };
        // The search all of these start from.
        const auto begin = [&] {
            clearSearch(ui.window, ui.root);
            if (!QTest::qWaitFor([&] { return ui.backend->activeView() == "all"; }, kWorkerMs))
                return false;
            pressChar(ui.window, '/');
            typeText(ui.window, described ? "dogs rose japan" : "rose japan");
            pressKey(ui.window, Qt::Key_Return);
            if (!ends() || chips() != "Rose, Japan" || search->text() != text)
                return false;
            pressChar(ui.window, '/');
            return QTest::qWaitFor([&] { return named(ui.root, "searchInput")->hasActiveFocus(); }, kWorkerMs) && all();
        };
        pressChar(ui.window, '/'); // the field is there from its first use
        auto *input = named(ui.root, "searchInput");
        QVERIFY(input);

        // Typed: only that is searched for.
        QVERIFY(begin());
        QCOMPARE(input->property("selectedText").toString(), text);
        const QColor selected = chipColor();
        QCOMPARE(selected, input->property("selectionColor").value<QColor>());
        QCOMPARE(ui.backend->totalCount(), 2);
        typeText(ui.window, "2020");
        QCOMPARE(input->property("text").toString(), QString("2020"));
        QCOMPARE(chips(), QString());
        QVERIFY(!all());
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(ends());
        QCOMPARE(chips(), QString("2020"));
        QCOMPARE(ui.backend->totalCount(), 72); // all of that year, not only hers in Japan
        const QStringList year = shownKeys(ui);
        QVERIFY(!year.isEmpty() && std::all_of(year.cbegin(), year.cend(), [](const QString &key) { return key.startsWith("icloud|2020-"); }));

        // Typed, and thought better of: the photos and what they are of are the same.
        QVERIFY(begin());
        const QStringList before = shownKeys(ui);
        typeText(ui.window, "2");
        QCOMPARE(chips(), QString());
        QCOMPARE(shownKeys(ui), before);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!input->hasActiveFocus());
        QCOMPARE(chips(), QString("Rose, Japan"));
        QCOMPARE(input->property("text").toString(), text);
        QCOMPARE(shownKeys(ui), before);

        // Typed over while a search with chips runs: they do not join it when it is done, as it stops.
        QVERIFY(begin());
        pressKey(ui.window, Qt::Key_End);
        worker.holdIndex(true);
        typeText(ui.window, " 2019");
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(search->isRunning());
        pressChar(ui.window, '/');
        QTRY_VERIFY(input->hasActiveFocus() && all());
        typeText(ui.window, "2020");
        QVERIFY(!search->isRunning());
        worker.holdIndex(false);
        QCOMPARE(chips(), QString());
        QCOMPARE(input->property("text").toString(), QString("2020"));

        // Erased.
        for (const auto key : {Qt::Key_Backspace, Qt::Key_Delete}) {
            QVERIFY(begin());
            pressKey(ui.window, key);
            QCOMPARE(chips(), QString());
            QCOMPARE(input->property("text").toString(), QString());
            QVERIFY(input->hasActiveFocus());
        }
        // Pasted over.
        QVERIFY(begin());
        QGuiApplication::clipboard()->setText("2020");
        QTest::keySequence(ui.window, QKeySequence::Paste);
        QCOMPARE(chips(), QString());
        QCOMPARE(input->property("text").toString(), QString("2020"));

        // Kept: what is typed adds to them.
        for (const auto key : {Qt::Key_Up, Qt::Key_Down, Qt::Key_End, Qt::Key_Home, Qt::Key_Left, Qt::Key_Right}) {
            QVERIFY(begin());
            if (key == Qt::Key_Down) { // on to the shelf, once that is loaded, where typing goes on in the field
                waitForSearchShelf(ui.window, ui.root);
                QTRY_VERIFY_WITH_TIMEOUT(search->suggestions()->isReady(), kWorkerMs);
                settle(ui.window);
            }
            pressKey(ui.window, key);
            QCOMPARE(input->hasActiveFocus(), key != Qt::Key_Down);
            QVERIFY(!all());
            QVERIFY(chipColor() != selected);
            typeText(ui.window, key == Qt::Key_Down ? "2019 " : " 2019 "); // on the shelf, a space first picks a picture
            QCOMPARE(chips(), QString("Rose, Japan"));
            QVERIFY(input->property("text").toString().contains(text) && input->property("text").toString().contains("2019"));
        }
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(ends());
        QCOMPARE(chips(), QString("Rose, Japan, 2019"));
        QVERIFY(begin());
        click(ui.window, input);
        QVERIFY(!all());
        QCOMPARE(chips(), QString("Rose, Japan"));
        // Beside the text too, on the bar's icon.
        QVERIFY(begin());
        click(ui.window, named(ui.root, "searchIcon"));
        QVERIFY(input->hasActiveFocus());
        QVERIFY(!all());
        QCOMPARE(chips(), QString("Rose, Japan"));
        // And on a chip, its name or its edge.
        for (const char *part : {"searchChipOpen0", "searchChip0"}) {
            QVERIFY(begin());
            auto *item = named(ui.root, part);
            QTest::mouseClick(ui.window, Qt::LeftButton, {}, item->mapToScene({2, item->height() / 2}).toPoint());
            QVERIFY2(!all(), part);
            QCOMPARE(chips(), QString("Rose, Japan"));
        }
        // Another window for a moment changes nothing.
        QVERIFY(begin());
        QWindow other;
        other.show();
        other.requestActivate();
        QTRY_VERIFY(!input->hasActiveFocus());
        ui.window->requestActivate();
        QTRY_VERIFY(input->hasActiveFocus());
        QCOMPARE(input->property("selectedText").toString(), text);
        QVERIFY(all());
        // A pick adds, and what is typed after it does too.
        QVERIFY(search->pickDates(20190301, 20190331));
        QMetaObject::invokeMethod(named(ui.root, "searchFieldLoader")->property("item").value<QQuickItem *>(), "pickedFrom", Q_ARG(QVariant, -1));
        QVERIFY(ends());
        QCOMPARE(search->chips().size(), 3);
        QVERIFY(!all());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Another search is read afresh: a word the last one had as plain text is a place again, though no chip went.
    void slashForgetsHowWordsWereRead() {
        UiHarness ui;
        QVERIFY(ui.init("search-anew-turned", "en", false, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2021-07-3"});
        auto *search = ui.backend->search();
        pressChar(ui.window, '/');
        typeText(ui.window, "japan");
        QTRY_COMPARE_WITH_TIMEOUT(readingShown(ui), QString("Place: Japan"), kWorkerMs);
        while (readingShown(ui) != "photos of \u201Cjapan\u201D" && search->turn(0)) { }
        QCOMPARE(readingShown(ui), QString("photos of \u201Cjapan\u201D"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shownKeys(ui), QStringList("icloud|2021-07-3"), kWorkerMs);
        QCOMPARE(search->chips().size(), 0);
        pressChar(ui.window, '/');
        typeText(ui.window, "japan");
        QTRY_COMPARE_WITH_TIMEOUT(readingShown(ui), QString("Place: Japan"), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The recording keeps the search's chips, not only its words: a chip added or removed
    // while the words stay empty is a new search in the record.
    void recordingKeepsSearchChips() {
        const TestRecording recording;
        const QString &dir = recording.dir;
        UiHarness ui;
        QVERIFY(ui.init("search-recorded", "en", false, seedMultiYearCatalog));
        QVERIFY(ui.backend->recording());
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        const auto chips = [&] { return named(ui.root, "searchChips")->property("count").toInt(); };

        pressKey(ui.window, Qt::Key_F, Qt::ControlModifier);
        typeText(ui.window, "march 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 6, kWorkerMs); // as searchChipsByKeyboardAndMouse
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 1, kWorkerMs);
        QTRY_VERIFY(named(ui.root, "searchChip0"));
        worker.find({"2019-03-1", "2019-04-1"});
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_End); // beside the chips there are
        typeText(ui.window, "\"exit\"");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 2, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 1, kWorkerMs);
        QTRY_VERIFY(named(ui.root, "searchChipRemove1"));
        click(ui.window, named(ui.root, "searchChipRemove0")); // the date goes
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 1, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 2, kWorkerMs);
        QVERIFY(ui.backend->search()->text().isEmpty());
        QCOMPARE(ui.backend->activeView(), QString("search"));
        chitra::rec::finish();

        QStringList searches;
        for (const QString &name : QDir(dir).entryList({"*.jsonl"}, QDir::Files)) {
            QFile f(QDir(dir).filePath(name));
            QVERIFY(f.open(QIODevice::ReadOnly));
            for (const QByteArray &line : f.readAll().split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("ev").toString() == "view" && !o.value("search").toString().isEmpty())
                    searches << o.value("search").toString();
            }
        }
        const auto has = [&](bool date, bool exit) {
            for (const QString &q : searches) {
                if (q.contains("March 2019") == date && q.contains("exit") == exit)
                    return true;
            }
            return false;
        };
        QVERIFY2(has(true, false) && has(true, true) && has(false, true), qPrintable(searches.join(" | ")));
        QVERIFY2(searches.last().startsWith('['), qPrintable(searches.last()));
    }

    void searchChipsByKeyboardAndMouse() {
        UiHarness ui;
        QVERIFY(ui.init("search-chips", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        const auto chips = [&] { return named(ui.root, "searchChips")->property("count").toInt(); };
        const auto text = [&] { return named(ui.root, "searchInput")->property("text").toString(); };

        // A date alone: its days, with the timeline.
        pressKey(ui.window, Qt::Key_F, Qt::ControlModifier);
        typeText(ui.window, "march 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 6, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-0"), kWorkerMs);
        QCOMPARE(ui.backend->gridGranularity(), QString("days"));
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 1, kWorkerMs);
        QVERIFY(text().isEmpty());
        QQuickItem *chip = nullptr;
        QTRY_VERIFY((chip = named(ui.root, "searchChip0"))); // drawn after it is counted
        QCOMPARE(QAccessible::queryAccessibleInterface(chip)->text(QAccessible::Name), QString("Date: March 2019"));

        // Text in photos as well.
        worker.find({"2019-03-1", "2019-04-1"});
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_End); // beside the chips there are
        typeText(ui.window, "\"exit\"");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 1, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 2, kWorkerMs);
        ui.snapshot("chips");

        // By mouse: the date goes, and what is left is searched for.
        click(ui.window, named(ui.root, "searchChipRemove0"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 2, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 1, kWorkerMs);

        // The × left the keyboard where it was, with the photos, and opened no shelf.
        QVERIFY(ui.hasVisibleLibraryFocus());
        QVERIFY(!ui.root->property("searchShelfOpen").toBool() && !ui.window->property("searchShelfOpen").toBool());
        // Backspace: back to its words, to edit; then to nothing, which ends the search.
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_End); // beside the chips there are
        pressKey(ui.window, Qt::Key_Backspace);
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 0, kWorkerMs);
        QCOMPARE(text(), QString("\"exit\""));
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        pressKey(ui.window, Qt::Key_Backspace);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QCOMPARE(ui.backend->totalCount(), 648);

        // By keyboard: Shift+Tab to a chip's button.
        pressChar(ui.window, '/');
        typeText(ui.window, "2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 72, kWorkerMs);
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchChipRemove0")->hasActiveFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        // The only chip gone, the keyboard is still in the field, as it was in the search (#710).
        QTRY_VERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!named(ui.root, "searchInput")->hasActiveFocus());

        // #929: photos by file name, either of two.
        pressChar(ui.window, '/');
        typeText(ui.window, "2019-03-1.PNG 2020-05-0.png");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 2, kWorkerMs);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(0), QString("icloud|2020-05-0"));
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(1), QString("icloud|2019-03-1"));
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 2, kWorkerMs);
        QTRY_VERIFY((chip = named(ui.root, "searchChip1")));
        QCOMPARE(QAccessible::queryAccessibleInterface(chip)->text(QAccessible::Name), QString("or File name: 2020-05-0.png"));
        QCOMPARE(named(ui.root, "searchChipJoin1")->property("text").toString(), QString("or"));

        // In Places both keys go to its own field.
        pressChar(ui.window, 'P');
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("map"), kWorkerMs);
        QQuickItem *places = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((places = named(ui.root, "mapSearchInput")) && places->isVisible(), kWorkerMs);
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(places->hasActiveFocus(), kWorkerMs);
        QVERIFY(places->property("text").toString().isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #566: a library where "Japan" is a place and an album, and "Rose" a person.
    static bool seedNamesCatalog(const QString &dataDir, const QString &rootDir) {
        return seedMultiYearCatalog(dataDir, rootDir)
            && execCatalog(dataDir,
                "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Rose Carter');"
                "UPDATE assets SET latitude = 35.68, longitude = 139.69 WHERE asset_id IN ('2019-03-0', '2019-03-1', '2019-03-2');"
                "UPDATE assets SET media_kinds = 128 WHERE asset_id IN ('2019-03-1', '2026-12-2');"
                "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'a1', 'album', 'Japan'), ('icloud', 'a2', 'album', 'Garden Party');"
                "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'a1', '2018-01-4'), ('icloud', 'a1', '2018-01-5'), "
                "('icloud', 'a2', '2020-05-1');"
                "INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model) VALUES ('icloud', '2019-03-2', 'Canon', 'PowerShot 9'), "
                "('icloud', '2021-07-3', 'Canon', 'PowerShot 9');");
    }

    // The pieces of the line as they are drawn, in order.
    static QList<QQuickItem *> readingPieces(const UiHarness &ui) {
        QList<QQuickItem *> out;
        QQuickItem *row = named(ui.root, "searchReadingRow");
        for (QQuickItem *item : row && row->isVisible() ? row->childItems() : QList<QQuickItem *>()) {
            if (item->objectName().startsWith("searchReadingPiece"))
                out << item;
        }
        return out;
    }
    static QString readingShown(const UiHarness &ui) {
        QStringList out;
        for (QQuickItem *piece : readingPieces(ui))
            out << piece->property("text").toString();
        return out.join(" | ");
    }

    void searchByNameShowsItsPhotos_data() {
        QTest::addColumn<QString>("typed");
        QTest::addColumn<QStringList>("shown");
        QTest::addColumn<QStringList>("kinds");
        QTest::newRow("place") << "japan" << QStringList{"2019-03-0", "2019-03-1", "2019-03-2"} << QStringList{"place"};
        QTest::newRow("album") << "garden party" << QStringList{"2020-05-1"} << QStringList{"album"};
        QTest::newRow("kind") << "screenshots" << QStringList{"2026-12-2", "2019-03-1"} << QStringList{"kind"};
        QTest::newRow("camera") << "powershot 9" << QStringList{"2021-07-3", "2019-03-2"} << QStringList{"camera"};
        // The index has them in another order, and better matches that aren't from there.
        QTest::newRow("place and description") << "dogs japan" << QStringList{"2019-03-2", "2019-03-0"} << QStringList{"place"};
        QTest::newRow("album and description") << "garden party dogs" << QStringList{"2020-05-1"} << QStringList{"album"};
        QTest::newRow("kind and description") << "screenshots dogs" << QStringList{"2019-03-1", "2026-12-2"} << QStringList{"kind"};
        QTest::newRow("camera and description") << "dogs powershot 9" << QStringList{"2019-03-2", "2021-07-3"} << QStringList{"camera"};
        QTest::newRow("person and place") << "rose japan" << QStringList{"2019-03-0", "2019-03-1", "2019-03-2"} << QStringList{"person", "place"};
    }
    void searchByNameShowsItsPhotos() {
        QFETCH(QString, typed);
        QFETCH(QStringList, shown);
        QFETCH(QStringList, kinds);
        UiHarness ui;
        QVERIFY(ui.init("search-names", "en", false, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2022-02-2", "2019-03-2", "2021-07-3", "2019-03-0", "2020-05-1", "2019-03-1", "2026-12-2"},
                    typed == "dogs japan" ? QList<double>{0.9, 0.5, 0.4, 0.3, 0.2, 0.01, 0.01}
                                                                             : QList<double>{0.9, 0.5, 0.4, 0.3, 0.2, 0.15, 0.1});
        worker.faces("p1", {"2022-02-2", "2019-03-0", "2019-03-1", "2019-03-2"});
        pressChar(ui.window, '/');
        typeText(ui.window, typed);
        QTRY_VERIFY_WITH_TIMEOUT(!readingPieces(ui).isEmpty(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QStringList found;
        for (int i = 0; i < ui.backend->rowModel()->totalAssets(); ++i)
            found << ui.backend->rowModel()->compositeKeyAt(i).section('|', 1);
        QCOMPARE(found, shown);
        for (const QString &id : std::as_const(shown))
            QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|" + id), kWorkerMs);
        QStringList chips;
        for (const QVariant &chip : ui.backend->search()->chips())
            chips << chip.toMap().value("kind").toString();
        QCOMPARE(chips, kinds);
        QVERIFY(readingPieces(ui).isEmpty()); // the count again
        auto *count = named(ui.root, "photoCountLabel");
        QTRY_VERIFY(count->isVisible());
        QCOMPARE(count->property("text").toString(), QStringLiteral("%1 item%2").arg(shown.size()).arg(shown.size() == 1 ? "" : "s"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #664: a description with a place says how many photos without a location match too, and lists them when asked.
    void searchOffersPhotosWithoutALocation() {
        UiHarness ui;
        QVERIFY(ui.init("search-unlocated", "en", false, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        // In Japan: 2019-03-2 and 2019-03-0 match. Without a location: 2022-02-2, 2021-07-3 and 2020-05-1; 2026-12-2 is below the floor.
        worker.find({"2022-02-2", "2019-03-2", "2021-07-3", "2019-03-0", "2020-05-1", "2019-03-1", "2026-12-2"},
                    {0.9, 0.5, 0.4, 0.3, 0.2, 0.01, 0.01});
        const auto found = [&] {
            QStringList ids;
            for (int i = 0; i < ui.backend->rowModel()->totalAssets(); ++i)
                ids << ui.backend->rowModel()->compositeKeyAt(i).section('|', 1);
            return ids;
        };
        const auto search = [&](const QString &typed, const QStringList &shown) {
            pressChar(ui.window, '/');
            if (!QTest::qWaitFor([&] { return named(ui.root, "searchInput")->hasActiveFocus(); }, kWorkerMs))
                return false;
            typeText(ui.window, typed);
            if (!QTest::qWaitFor([&] { return !readingPieces(ui).isEmpty(); }, kWorkerMs))
                return false;
            pressKey(ui.window, Qt::Key_Return);
            return QTest::qWaitFor([&] { return ui.backend->activeView() == "search" && !ui.backend->search()->isRunning() && found() == shown; },
                                   kWorkerMs);
        };
        auto *note = named(ui.root, "unlocatedNote");
        auto *button = named(ui.root, "unlocatedButton");
        QVERIFY(note && button);

        // A place alone: nothing is said.
        QVERIFY(search("japan", {"2019-03-0", "2019-03-1", "2019-03-2"}));
        settle(ui.window);
        QVERIFY(!note->isVisible());
        clearSearch(ui.window, ui.root);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);

        // With a description, one line over the photos, and a click lists them in the place's stead.
        QVERIFY(search("dogs japan", {"2019-03-2", "2019-03-0"}));
        QTRY_VERIFY_WITH_TIMEOUT(note->isVisible(), kWorkerMs);
        QCOMPARE(named(ui.root, "unlocatedNoteText")->property("text").toString(), QString("3 photos without a location match too."));
        QVERIFY(!named(ui.root, "unlocatedNoteText")->property("truncated").toBool());
        QCOMPARE(button->property("text").toString(), QString("Show"));
        QAccessibleInterface *spoken = QAccessible::queryAccessibleInterface(button);
        QCOMPARE(spoken->role(), QAccessible::Button);
        QCOMPARE(spoken->text(QAccessible::Name), QString("Show"));
        settle(ui.window);
        QVERIFY(note->mapToScene(QPointF(0, note->height())).y() <= named(ui.root, "gridArea")->mapToScene(QPointF()).y()); // over no photo
        ui.snapshot("unlocated");
        click(ui.window, button);
        QTRY_COMPARE_WITH_TIMEOUT(found(), QStringList({"2022-02-2", "2021-07-3", "2020-05-1"}), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QCOMPARE(ui.backend->search()->chips(), QVariantList({QVariantMap{{"kind", "place"}, {"label", "No location"}}}));
        QCOMPARE(named(ui.root, "searchChips")->property("count").toInt(), 1);
        QVERIFY(!note->isVisible());
        for (const char *id : {"2022-02-2", "2021-07-3", "2020-05-1"})
            QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile(QString("icloud|") + id), kWorkerMs);
        clearSearch(ui.window, ui.root);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);

        // By keyboard: Tab reaches it, and Return or Space chooses it, not the photo that has the keys.
        for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Space}) {
            QVERIFY(search("dogs japan", {"2019-03-2", "2019-03-0"}));
            QTRY_VERIFY_WITH_TIMEOUT(note->isVisible(), kWorkerMs);
            for (int i = 0; i < 20 && !button->hasActiveFocus(); ++i)
                pressKey(ui.window, Qt::Key_Tab);
            QVERIFY(button->hasActiveFocus());
            pressKey(ui.window, key);
            QTRY_COMPARE_WITH_TIMEOUT(found(), QStringList({"2022-02-2", "2021-07-3", "2020-05-1"}), kWorkerMs);
            QVERIFY(!ui.backend->viewerOpen());
            QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs); // the photos have the keys again
            clearSearch(ui.window, ui.root);
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        }

        // The line goes while Show has the keys (Esc leaves the search): the photos get them, and Return opens one.
        QVERIFY(search("dogs japan", {"2019-03-2", "2019-03-0"}));
        QTRY_VERIFY_WITH_TIMEOUT(note->isVisible(), kWorkerMs);
        for (int i = 0; i < 20 && !button->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(button->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QTRY_VERIFY(!note->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerOpen(), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #914: a place no photo is in is said over the photos, in place of the other notes, until the search changes.
    void searchSaysWhereNoPhotoIs() {
        UiHarness ui;
        QVERIFY(ui.init("search-absent-place", "en", false, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2022-02-2", "2019-03-2", "2021-07-3", "2019-03-0"}, {0.9, 0.5, 0.4, 0.3});
        worker.faces("p1", {"2022-02-2", "2019-03-0", "2019-03-2"});
        auto *absent = named(ui.root, "absentPlaceNote");
        auto *unlocated = named(ui.root, "unlocatedNote");
        auto *byFace = named(ui.root, "byFaceNote");
        QVERIFY(absent && unlocated && byFace);
        const auto search = [&](const QString &typed) {
            pressChar(ui.window, '/');
            if (!QTest::qWaitFor([&] { return named(ui.root, "searchInput")->hasActiveFocus(); }, kWorkerMs))
                return false;
            typeText(ui.window, typed);
            if (!QTest::qWaitFor([&] { return !readingPieces(ui).isEmpty(); }, kWorkerMs))
                return false;
            pressKey(ui.window, Qt::Key_Return);
            return QTest::qWaitFor([&] { return ui.backend->activeView() == "search" && !ui.backend->search()->isRunning(); }, kWorkerMs);
        };
        const auto shown = [&] {
            settle(ui.window);
            QStringList notes;
            for (QQuickItem *note : {absent, unlocated, byFace}) {
                if (note->isVisible())
                    notes << note->objectName();
            }
            return notes.join(' ');
        };
        const auto leave = [&] {
            clearSearch(ui.window, ui.root);
            return QTest::qWaitFor([&] { return ui.backend->activeView() == "all"; }, kWorkerMs) && shown().isEmpty();
        };
        const QString line = QString::fromUtf8("No photos with a location in Zürich. These may look like it.");

        // Nothing is said while it is only typed.
        QVERIFY(search("in zurich"));
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QString("absentPlaceNote"), kWorkerMs);
        QCOMPARE(absent->property("text").toString(), line);
        QVERIFY(absent->mapToScene(QPointF(0, absent->height())).y() <= named(ui.root, "gridArea")->mapToScene(QPointF()).y());
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2022-02-2"), kWorkerMs);
        QVERIFY(leave());
        pressChar(ui.window, '/');
        typeText(ui.window, "zurich");
        QTRY_VERIFY_WITH_TIMEOUT(!readingPieces(ui).isEmpty(), kWorkerMs);
        QCOMPARE(shown(), QString());
        QVERIFY(leave());

        // One line at a time: before the photos without a location, and before the faces.
        QVERIFY(search("dogs in zurich japan"));
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QString("absentPlaceNote"), kWorkerMs);
        QVERIFY(ui.backend->search()->unlocated() > 0);
        QVERIFY(leave());
        QVERIFY(search("rose in zurich"));
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QString("absentPlaceNote"), kWorkerMs);
        QVERIFY(!ui.backend->search()->byFace().isEmpty());
        QVERIFY(leave());
        QVERIFY(search("rose dogs japan"));
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QString("unlocatedNote"), kWorkerMs);
        QVERIFY(!ui.backend->search()->byFace().isEmpty());
        QVERIFY(leave());
        QVERIFY(search("rose dogs"));
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QString("byFaceNote"), kWorkerMs);
        QVERIFY(leave());

        // Without a photo in Japan, but one that may be: the way to that one.
        worker.find({"2022-02-2"});
        QVERIFY(search("dogs in zurich japan"));
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QString("unlocatedNote"), kWorkerMs);
        QCOMPARE(ui.backend->totalCount(), 0);
        QVERIFY(leave());

        // Without any photo, the heading says it.
        worker.find({});
        QVERIFY(search("zurich"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchStateTitle"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(named(ui.root, "searchStateTitle")->property("text").toString(),
                                  QString::fromUtf8("No photos with a location in Zürich"), kWorkerMs);
        QCOMPARE(shown(), QString());
        QVERIFY(leave());
        QVERIFY(search("giraffes"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchStateTitle"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(named(ui.root, "searchStateTitle")->property("text").toString(), QString("No photos match"), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Every keystroke is read, and moves neither the photos nor the field.
    void searchReadingFollowsTheKeystrokes() {
        UiHarness ui;
        QVERIFY(ui.init("search-reading", "en", false, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        ui.window->resize(1400, 800);
        QTRY_COMPARE(ui.root->width(), 1400.0);
        auto *grid = named(ui.root, "gridList");
        QVERIFY(QMetaObject::invokeMethod(grid, "positionViewAtIndex", Q_ARG(int, ui.backend->rowModel()->rowForAssetIndex(300)), Q_ARG(int, 0)));
        settle(ui.window);
        const auto photos = [&] { return std::pair(grid->property("contentY").toReal(), sceneRect(named(ui.root, "gridArea"))); };
        const auto before = photos();
        QVERIFY(before.first > 1000);
        pressChar(ui.window, '/');
        // The shelf under the bar (#697) moves the photos down once, as the field is used, and then never.
        const qreal shelf = waitForSearchShelf(ui.window, ui.root);
        auto *count = named(ui.root, "photoCountLabel");
        QVERIFY(count->isVisible());
        const QRectF field = sceneRect(named(ui.root, "searchBox")), counted = sceneRect(count);
        const auto open = photos();
        QCOMPARE(open.first, before.first);
        QCOMPARE(open.second, before.second.adjusted(0, shelf, 0, 0));

        const QList<std::pair<QString, QString>> steps{
            {"rose", "Person: Rose Carter"},
            {" garden", "Person: Rose Carter | photos of “garden”"},
            {" japan", "Person: Rose Carter | photos of “garden” | Place: Japan"},
            {" 2024", "Person: Rose Carter | photos of “garden” | Place: Japan | Date: 2024"},
            {" \"exit\"", "Person: Rose Carter | photos of “garden” | Place: Japan | Date: 2024 | Text in photos: exit"},
        };
        typeText(ui.window, "r");
        QTRY_COMPARE_WITH_TIMEOUT(readingShown(ui), QString("photos of “r”"), kWorkerMs); // the names are here
        pressKey(ui.window, Qt::Key_Backspace);
        QVERIFY(readingPieces(ui).isEmpty());
        QVERIFY(count->isVisible());
        for (const auto &[typed, line] : steps) {
            for (const QChar c : typed) {
                typeText(ui.window, QString(c));
                QVERIFY(!readingPieces(ui).isEmpty());
                QVERIFY(!count->isVisible());
                settle(ui.window);
                QCOMPARE(photos(), open);
                QCOMPARE(sceneRect(named(ui.root, "searchBox")), field);
            }
            QCOMPARE(readingShown(ui), line);
        }
        // In the count's place, on its line, one after the other.
        QVERIFY(named(ui.root, "searchReadingLead")->isVisible() || named(ui.root, "searchReadingCut")->isVisible());
        const QRectF line = sceneRect(named(ui.root, "searchReading"));
        QCOMPARE(line.left(), counted.left());
        QVERIFY(qAbs(line.center().y() - counted.center().y()) <= 1);
        QVERIFY(line.right() <= field.left());
        qreal x = -10000;
        for (QQuickItem *piece : readingPieces(ui)) {
            QVERIFY(sceneRect(piece).left() > x);
            x = sceneRect(piece).right();
        }
        QVERIFY(ui.snapshot("line"));
        QCOMPARE(worker.asked().size(), 0);

        // What is left unsearched when the photos are clicked stays, and Escape clears it.
        click(ui.window, ui.visibleTile(ui.backend->rowModel()->compositeKeyAt(302)));
        QVERIFY(!named(ui.root, "searchInput")->hasActiveFocus());
        QVERIFY(!readingPieces(ui).isEmpty());
        pressKey(ui.window, Qt::Key_Escape); // the selection, if the click made one
        if (!readingPieces(ui).isEmpty())
            pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(readingPieces(ui).isEmpty());
        QVERIFY(count->isVisible());
        QVERIFY(named(ui.root, "searchInput")->property("text").toString().isEmpty());
        QCOMPARE(ui.backend->totalCount(), 648);

        // Also text that reads as nothing.
        pressChar(ui.window, '/');
        typeText(ui.window, "\"\"");
        click(ui.window, ui.visibleTile(ui.backend->rowModel()->compositeKeyAt(302)));
        for (int i = 0; i < 2; ++i) // the selection, if the click made one
            pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(named(ui.root, "searchInput")->property("text").toString().isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Down, a click and the keyboard alone turn a part, down to the plain word; Enter runs what is shown.
    void searchReadingsCanBeTurned() {
        UiHarness ui;
        QVERIFY(ui.init("search-turned", "en", false, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2022-02-2", "2019-03-2"}, {0.9, 0.5});
        ui.window->resize(1400, 800);
        QTRY_COMPARE(ui.root->width(), 1400.0);
        const auto shown = [&] {
            QStringList ids;
            for (int i = 0; i < ui.backend->rowModel()->totalAssets(); ++i)
                ids << ui.backend->rowModel()->compositeKeyAt(i).section('|', 1);
            return ids;
        };
        const auto start = [&](const QString &typed, const QString &line) {
            clearSearch(ui.window, ui.root);
            pressChar(ui.window, '/');
            typeText(ui.window, typed);
            QTRY_COMPARE_WITH_TIMEOUT(readingShown(ui), line, kWorkerMs);
        };
        const auto focused = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->hasActiveFocus();
        };

        // Shift+Tab: the last part that has other readings; Enter turns it, round to the first again.
        start("rose japan", "Person: Rose Carter | Place: Japan");
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(focused("searchReadingPiece1"));
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | Album: Japan"));
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | photos of “japan”"));
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | Place: Japan"));
        QVERIFY(focused("searchReadingPiece1"));

        // Down from the text is always the shelf, whatever is typed.
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(focused("searchInput"));
        waitForSearchShelf(ui.window, ui.root);
        pressKey(ui.window, Qt::Key_Down);
        QVERIFY(focused("searchShelfTiles"));
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | Place: Japan"));

        // Enter runs the reading on the line.
        start("japan", "Place: Japan");
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(readingShown(ui), QString("Album: Japan"));
        pressKey(ui.window, Qt::Key_Tab);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QStringList({"2018-01-4", "2018-01-5"}), kWorkerMs);
        QTRY_VERIFY(ui.visibleTile("icloud|2018-01-4"));

        // A click, without taking the keyboard from the field. The words join the description.
        start("japan dogs", "Place: Japan | photos of “dogs”");
        settle(ui.window);
        click(ui.window, readingPieces(ui).first());
        QCOMPARE(readingShown(ui), QString("Album: Japan | photos of “dogs”"));
        settle(ui.window);
        click(ui.window, readingPieces(ui).first());
        QCOMPARE(readingShown(ui), QString("photos of “japan dogs”"));
        QVERIFY(focused("searchInput"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QStringList({"2022-02-2", "2019-03-2"}), kWorkerMs);
        QCOMPARE(worker.asked().last(), QString("describe japan dogs"));

        // The parts stand before the text: Shift+Tab goes back over them, past the one without a choice, and Tab on
        // to the text.
        start("rose garden japan", "Person: Rose Carter | photos of “garden” | Place: Japan");
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(focused("searchReadingPiece2"));
        QVERIFY(!named(ui.root, "granularitySwitcher")->isVisible()); // still in the search
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(focused("searchReadingPiece0"));
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(focused("searchReadingPiece2"));
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(focused("searchInput"));
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(focused("searchReadingPiece2"));
        // Enter and Space turn it, and the keyboard stays on it, also as a word in the description.
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | photos of “garden” | Album: Japan"));
        QVERIFY(focused("searchReadingPiece2"));
        pressKey(ui.window, Qt::Key_Space);
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | photos of “garden japan”"));
        QVERIFY(focused("searchReadingPiece1"));
        auto *accessible = QAccessible::queryAccessibleInterface(named(ui.root, "searchReadingPiece1"));
        QCOMPARE(accessible->role(), QAccessible::Button);
        QCOMPARE(accessible->text(QAccessible::Name), QString("photos of “garden japan”"));
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(focused("searchReadingPiece0"));
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(readingShown(ui), QString("photos of “rose garden japan”"));
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(focused("searchInput"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().value(worker.asked().size() - 1), QString("describe rose garden japan"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);

        // Down goes to the shelf from a part and from a chip as it does from the text, and turns nothing (#808).
        start("rose garden japan", "Person: Rose Carter | photos of “garden” | Place: Japan");
        waitForSearchShelf(ui.window, ui.root);
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(focused("searchReadingPiece2"));
        pressKey(ui.window, Qt::Key_Down);
        QVERIFY(focused("searchShelfTiles"));
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | photos of “garden” | Place: Japan"));
        pressKey(ui.window, Qt::Key_Up);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->activeView() == "search" && !ui.backend->search()->isRunning(), kWorkerMs);
        pressChar(ui.window, '/');
        waitForSearchShelf(ui.window, ui.root);
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(focused("searchChipRemove1"));
        pressKey(ui.window, Qt::Key_Down);
        QVERIFY(focused("searchShelfTiles"));
        pressKey(ui.window, Qt::Key_Escape);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);

        // The line follows the catalog, and the keyboard stays on the part it was on.
        start("rose garden japan", "Person: Rose Carter | photos of “garden” | Place: Japan");
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(focused("searchReadingPiece2"));
        QVERIFY(execCatalog(ui.dir.filePath("data"), "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'a3', 'album', 'Garden');"));
        ui.backend->search()->catalogChanged();
        QTRY_COMPARE_WITH_TIMEOUT(readingShown(ui), QString("Person: Rose Carter | Album: Garden | Place: Japan"), kWorkerMs);
        QVERIFY(focused("searchReadingPiece2"));
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | Album: Garden | Album: Japan"));

        // A chip turned back into words says so, and can be the place again.
        start("japan", "Place: Japan");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QStringList({"2019-03-0", "2019-03-1", "2019-03-2"}), kWorkerMs);
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_End); // beside the chips there are
        pressKey(ui.window, Qt::Key_Backspace);
        QCOMPARE(readingShown(ui), QString("photos of “japan”"));
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(readingShown(ui), QString("Place: Japan"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // One row, inside its place in the bar; what is being typed stays in sight.
    void searchReadingFitsTheBar_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<int>("width");
        for (const char *language : {"en", "ar", "de"}) {
            for (const int width : {1400, 720})
                QTest::addRow("%s-%d", language, width) << QString(language) << width;
        }
    }
    void searchReadingFitsTheBar() {
        QFETCH(QString, language);
        QFETCH(int, width);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("search-reading-%1-%2").arg(language).arg(width), language, false, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->resize(width, 600);
        QTRY_COMPARE(ui.root->width(), qreal(width));
        const bool rtl = language == "ar";
        pressChar(ui.window, '/');
        typeText(ui.window, "rose japan 2024");
        QTRY_COMPARE_WITH_TIMEOUT(readingPieces(ui).size(), 3, kWorkerMs);
        settle(ui.window);
        const auto check = [&] {
            const QRectF line = sceneRect(named(ui.root, "searchReading")), last = sceneRect(readingPieces(ui).last());
            QVERIFY(line.width() > 60);
            QVERIFY(sceneRect(named(ui.root, "gridBar")).contains(line));
            for (const char *other : {"viewHeading", "searchBox", "gridInfoButton"}) {
                auto *item = named(ui.root, other);
                QVERIFY2(!item->isVisible() || !sceneRect(item).intersects(line), other);
            }
            QVERIFY(last.left() >= line.left() - 0.5 && last.right() <= line.right() + 0.5);
            const QRectF first = sceneRect(readingPieces(ui).first());
            QVERIFY(rtl ? first.left() > last.left() : first.left() < last.left()); // from the side one reads from
        };
        check();
        if (QTest::currentTestFailed())
            return;
        QVERIFY(ui.snapshot("short"));
        typeText(ui.window, " a long walk in the hills on a rainy day with two brown dogs and a red umbrella");
        QTRY_COMPARE(readingPieces(ui).size(), 4);
        settle(ui.window);
        QVERIFY(named(ui.root, "searchReadingCut")->isVisible());
        QVERIFY(!named(ui.root, "searchReadingLead")->isVisible());
        check();
        if (QTest::currentTestFailed())
            return;
        QVERIFY(ui.snapshot("long"));
        // All of it is there to be read out, and the keyboard brings back what is out of sight.
        QVERIFY(QAccessible::queryAccessibleInterface(named(ui.root, "searchReading"))->text(QAccessible::Name).contains("Rose Carter"));
        for (int i = 0; i < 40 && !readingPieces(ui).first()->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        settle(ui.window);
        const QRectF line = sceneRect(named(ui.root, "searchReading")), first = sceneRect(readingPieces(ui).first());
        QVERIFY(readingPieces(ui).first()->hasActiveFocus());
        QVERIFY(first.left() >= line.left() - 0.5 && first.right() <= line.right() + 0.5);
        // Also when the room changes, up to where all of it fits.
        for (const int wider : {width + 100, 3200}) {
            ui.window->resize(wider, 600);
            QTRY_COMPARE(ui.root->width(), qreal(wider));
            settle(ui.window);
            QVERIFY(readingPieces(ui).first()->hasActiveFocus());
            const QRectF line = sceneRect(named(ui.root, "searchReading")), first = sceneRect(readingPieces(ui).first());
            QVERIFY2(first.left() >= line.left() - 0.5 && first.right() <= line.right() + 0.5, qPrintable(QString::number(wider)));
        }
        QVERIFY(!named(ui.root, "searchReadingCut")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    static void resizeWithInfo(UiHarness &ui, int width, bool info) {
        ui.window->resize(width, 600);
        QTRY_COMPARE(ui.root->width(), qreal(width));
        ui.backend->info()->setOpen(info); // not by its key: held for long, as on a slow machine, that only peeks
        settle(ui.window);
    }

    // #624: the full name is cut while its last letters are typed, then fits, then is cut again by the
    // next word. The line then went on showing its beginning.
    void cutSearchReadingKeepsItsEnd_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<int>("width");
        QTest::addColumn<bool>("info");
        for (const char *language : {"en", "ar"}) {
            QTest::addRow("%s-1000-info", language) << QString(language) << 1000 << true;
            QTest::addRow("%s-720", language) << QString(language) << 720 << false;
        }
    }
    void cutSearchReadingKeepsItsEnd() {
        QFETCH(QString, language);
        QFETCH(int, width);
        QFETCH(bool, info);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("search-reading-end-%1-%2").arg(language).arg(width), language, false, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        resizeWithInfo(ui, width, info);
        if (QTest::currentTestFailed())
            return;
        pressChar(ui.window, '/');
        QString typed;
        bool wasCut = false, fitAfterCut = false;
        for (const QChar c : QStringLiteral("rose carter japan favorites 2024 dogs")) {
            typeText(ui.window, QString(c));
            typed += c;
            if (typed == "r") // the names are read by then
                QTRY_VERIFY_WITH_TIMEOUT(!readingPieces(ui).isEmpty(), kWorkerMs);
            settle(ui.window);
            const QList<QQuickItem *> pieces = readingPieces(ui);
            QVERIFY(!pieces.isEmpty());
            const bool cut = named(ui.root, "searchReadingCut")->isVisible();
            fitAfterCut = fitAfterCut || (wasCut && !cut);
            wasCut = wasCut || cut;
            const QRectF line = sceneRect(named(ui.root, "searchReading")), last = sceneRect(pieces.last());
            QVERIFY2(last.left() >= line.left() - 0.5 && last.right() <= line.right() + 0.5, qPrintable(typed));
            if (cut) // up to the edge
                QVERIFY2(qAbs(language == "ar" ? last.left() - line.left() : last.right() - line.right()) < 1, qPrintable(typed));
        }
        QVERIFY(fitAfterCut && wasCut); // the texts still do what this is about
        QCOMPARE(readingPieces(ui).size(), 5);
        QVERIFY(ui.snapshot("end"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // WCAG's contrast of two opaque colors.
    static double contrast(const QColor &a, const QColor &b) {
        const auto light = [](const QColor &color) {
            const auto part = [](double c) { return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
            return 0.2126 * part(color.redF()) + 0.7152 * part(color.greenF()) + 0.0722 * part(color.blueF()) + 0.05;
        };
        return std::max(light(a), light(b)) / std::min(light(a), light(b));
    }

    // #624: all of a cut reading, in the window.
    void cutSearchReadingIsWholeInItsTooltip_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<int>("width");
        QTest::addColumn<bool>("info");
        QTest::newRow("light-1000-info") << "en" << true << 1000 << true;
        QTest::newRow("dark-720") << "en" << false << 720 << false;
        QTest::newRow("ar-light-720") << "ar" << true << 720 << false;
    }
    void cutSearchReadingIsWholeInItsTooltip() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(int, width);
        QFETCH(bool, info);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("search-reading-tip-%1").arg(QTest::currentDataTag()), language, light, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        resizeWithInfo(ui, width, info);
        if (QTest::currentTestFailed())
            return;
        pressChar(ui.window, '/');
        typeText(ui.window, "rose carter japan favorites 2024 a long walk in the hills on a rainy day with two brown dogs and a red umbrella");
        QTRY_COMPARE_WITH_TIMEOUT(readingPieces(ui).size(), 5, kWorkerMs);
        settle(ui.window);
        auto *line = named(ui.root, "searchReading");
        QTest::mouseMove(ui.window, QPoint(width / 2, 300)); // the last window's pointer may be where it goes next
        QTest::mouseMove(ui.window, line->mapToScene(QPointF(line->width() / 2, line->height() / 2)).toPoint());
        QObject *tip = nullptr;
        QTRY_VERIFY((tip = ui.window->findChild<QObject *>("searchReadingTip")) && tip->property("opened").toBool());
        settle(ui.window);
        auto *text = tip->property("contentItem").value<QQuickItem *>();
        auto *background = tip->property("background").value<QQuickItem *>();
        QVERIFY(text && background);
        QString all = text->property("text").toString();
        for (QQuickItem *piece : readingPieces(ui))
            QVERIFY2(all.contains(piece->property("text").toString()), qPrintable(all));
        const QRectF box = sceneRect(background), words = sceneRect(text), at = sceneRect(line);
        QVERIFY(QRectF(0, 0, ui.root->width(), ui.root->height()).contains(box));
        QVERIFY(box.contains(words));
        QVERIFY(box.width() <= 440);
        QVERIFY(text->property("lineCount").toInt() > 1);
        QVERIFY(text->property("contentWidth").toReal() <= text->width() + 0.5); // no line of it runs out
        QVERIFY(text->property("contentHeight").toReal() <= text->height() + 0.5);
        QVERIFY(!text->property("truncated").toBool());
        QVERIFY(box.top() >= at.bottom()); // the line itself stays in sight
        QVERIFY(contrast(text->property("color").value<QColor>(), background->property("color").value<QColor>()) >= 4.5);
        QVERIFY(ui.snapshot("tip"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #624: some of what was searched for can be read in the field, in the smallest window too.
    void searchFieldStaysReadableInANarrowBar_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QString>("typed");
        QTest::addColumn<int>("chips");
        QTest::addColumn<bool>("upload"); // with the import button's place in the bar
        QTest::newRow("en-description") << "en" << "sleeping dogs" << 0 << false;
        QTest::newRow("en-chip") << "en" << "garden party" << 1 << false;
        QTest::newRow("en-chips") << "en" << "rose japan" << 2 << false;
        // The longest title and count, and the other direction.
        for (const char *language : {"en", "ar", "de"}) {
            QTest::addRow("%s-many-chips", language) << QString(language) << "rose japan 2019" << 3 << false;
            QTest::addRow("%s-chip-and-description", language) << QString(language) << "garden party dogs" << 1 << false;
        }
        QTest::newRow("en-upload") << "en" << "garden party dogs" << 1 << true;
        QTest::newRow("en-personal") << "en" << "garden party dogs" << 1 << false;
    }
    void searchFieldStaysReadableInANarrowBar() {
        QFETCH(QString, language);
        QFETCH(QString, typed);
        QFETCH(int, chips);
        QFETCH(bool, upload);
        UiHarness ui;
        QString sidecar;
        if (upload) {
            sidecar = ui.dir.filePath("upload.py");
            QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), sidecar));
            QVERIFY(QFile::setPermissions(sidecar, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
            qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        }
        QVERIFY(ui.init(QStringLiteral("search-narrow-%1").arg(QTest::currentDataTag()), language, false, [](const QString &dataDir, const QString &rootDir) {
            return seedNamesCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id = '2018-01-0';");
        }, sidecar, upload));
        if (upload)
            QTRY_VERIFY_WITH_TIMEOUT(ui.backend->canUpload(), kWorkerMs);
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        const bool personal = QByteArray(QTest::currentDataTag()).endsWith("personal"); // its name would be in the bar
        if (personal) {
            ui.backend->setLibrary("personal");
            QTRY_COMPARE(ui.backend->totalCount(), 647);
            QVERIFY(named(ui.root, "viewLibraryLabel")->isVisible());
        }
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2", "2020-05-1", "2019-03-0"});
        worker.faces("p1", {"2019-03-0", "2019-03-1", "2019-03-2"});
        resizeWithInfo(ui, 720, true);
        if (QTest::currentTestFailed())
            return;
        pressChar(ui.window, '/');
        typeText(ui.window, typed);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->search()->property("reading").toList().size() > 0, kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        auto *input = named(ui.root, "searchInput");
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->totalCount() > 0 && !input->hasActiveFocus(), kWorkerMs); // the photos have it
        settle(ui.window);
        QVERIFY(ui.snapshot("entered"));
        const QRectF bar = sceneRect(named(ui.root, "gridBar")), box = sceneRect(named(ui.root, "searchBox"));
        const QRectF info = sceneRect(named(ui.root, "gridInfoButton"));
        QVERIFY(bar.width() < 300); // what this is about
        if (personal) // said by the sidebar alone
            QVERIFY(!named(ui.root, "viewLibraryLabel")->isVisible() && ui.window->property("sidebarOpen").toBool());
        if (personal) { // without the sidebar the name is back in the bar, cut rather than pushing the rest out
            ui.window->resize(520, 600);
            QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
            settle(ui.window);
            const QRectF tile = sceneRect(named(ui.root, "gridBar")).adjusted(15, 0, -15, 0);
            const QRectF label = sceneRect(named(ui.root, "viewLibraryLabel")), field = sceneRect(named(ui.root, "searchBox"));
            QVERIFY(named(ui.root, "viewLibraryLabel")->isVisible());
            QVERIFY(tile.contains(label) && tile.contains(field) && tile.contains(sceneRect(named(ui.root, "gridInfoButton"))));
            QVERIFY(!label.intersects(field) && field.width() >= 120);
            QVERIFY(ui.snapshot("tile"));
            ui.window->resize(720, 600);
            QTRY_VERIFY(named(ui.root, "sidebar")->isVisible());
            settle(ui.window);
        }
        QVERIFY2(box.width() >= 120, qPrintable(QString::number(box.width())));
        QVERIFY(bar.contains(box) && bar.contains(info) && !box.intersects(info));
        QVERIFY(input->isVisible());
        QVERIFY(box.contains(sceneRect(named(ui.root, "searchClearButton"))));
        QCOMPARE(ui.backend->search()->chips().size(), chips);
        if (typed.endsWith("dogs"))
            QVERIFY2(input->width() >= 45, qPrintable(QString::number(input->width())));
        if (chips > 0) { // the last one whole, with some of its name
            QQuickItem *view = named(ui.root, "searchChips"), *last = named(ui.root, qPrintable(QStringLiteral("searchChip%1").arg(chips - 1)));
            const auto inSight = [view](QQuickItem *item) { // the list is moved after the frame that changed its room
                const QRectF at = sceneRect(item), room = sceneRect(view);
                return at.left() >= room.left() - 0.5 && at.right() <= room.right() + 0.5;
            };
            QTRY_VERIFY(inSight(last));
            QVERIFY2(last->width() >= 45, qPrintable(QString::number(last->width())));
            QVERIFY(box.contains(sceneRect(last)));
            // The first one, when the keyboard is on it, also when the room changes.
            auto *remove = named(ui.root, "searchChipRemove0");
            remove->forceActiveFocus(Qt::BacktabFocusReason);
            QTRY_VERIFY(inSight(remove));
            for (const int width : {900, 720}) {
                ui.window->resize(width, 600);
                QTRY_COMPARE(ui.root->width(), qreal(width));
                settle(ui.window);
                QVERIFY(remove->hasActiveFocus());
                QTRY_VERIFY2(inSight(remove), qPrintable(QString::number(width)));
            }
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // So that Recently Added shows them all.
    static bool makeAllRecent(const QString &dataDir) {
        return execCatalog(dataDir, qPrintable(QStringLiteral("UPDATE assets SET added_epoch_ms = %1;").arg(QDateTime::currentMSecsSinceEpoch() - 1000)));
    }

    // #478: whoever goes elsewhere while the field has the keyboard, typing or waiting for a search,
    // has the keys for what is there then.
    void leavingTheSearchFieldHandsOverTheKeyboard_data() {
        QTest::addColumn<QString>("to");
        QTest::addColumn<bool>("running");
        for (const char *to : {"navFavorites", "navRecent", "navAll", "navPeople", "rail", "show"}) {
            QTest::addRow("%s, typing", to) << to << false;
            QTest::addRow("%s, searching", to) << to << true;
        }
    }
    void leavingTheSearchFieldHandsOverTheKeyboard() {
        QFETCH(QString, to);
        QFETCH(bool, running);
        UiHarness ui;
        QVERIFY(ui.init("search-left", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedPeopleCatalog(dataDir, rootDir) && makeAllRecent(dataDir)
                && execCatalog(dataDir, "UPDATE assets SET is_favorite = 1;");
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts());
        worker.find({"2019-03-2"});
        worker.hold(running);
        pressChar(ui.window, '/');
        auto *input = named(ui.root, "searchInput");
        QTRY_VERIFY(input && input->hasActiveFocus());
        typeText(ui.window, "dogs");
        if (running) {
            pressKey(ui.window, Qt::Key_Return);
            QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        }
        QCOMPARE(input->hasActiveFocus(), !running); // Enter handed it over already
        if (to == "show") {
            ui.backend->openViewerForKeys({"icloud|2026-12-3"});
            QTRY_VERIFY_WITH_TIMEOUT(!input->hasActiveFocus() && ui.backend->viewerOpen(), kWorkerMs);
            pressKey(ui.window, Qt::Key_Escape);
            QVERIFY(!ui.backend->viewerOpen());
        } else if (to == "rail") {
            auto *march = ui.scrollScrubberToMonth(2019, 3);
            QVERIFY(march);
            click(ui.window, march);
            QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-0"), kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!input->hasActiveFocus(), kWorkerMs);
        } else {
            click(ui.window, named(ui.root, qPrintable(to)));
            worker.hold(false); // for the question of People
            QTRY_VERIFY_WITH_TIMEOUT(!input->hasActiveFocus(), kWorkerMs);
        }
        QVERIFY(!ui.backend->search()->isRunning());
        if (to == "navPeople") {
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleGrid") && named(ui.root, "peopleGrid")->hasActiveFocus(), kWorkerMs);
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(ui.backend->totalCount() > 0, kWorkerMs);
            settle(ui.window);
            const int focused = ui.backend->focusedIndex();
            pressKey(ui.window, Qt::Key_Right);
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->focusedIndex(), qMax(0, focused) + 1, kWorkerMs);
        }
        if (to == "navFavorites" || to == "navRecent" || to == "navPeople") {
            QTest::keyClick(ui.window, Qt::Key_Left, Qt::AltModifier);
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The clear button empties the field to type in it again: that isn't going elsewhere.
    void clearingTheSearchKeepsTheKeyboard() {
        UiHarness ui;
        QVERIFY(ui.init("search-clear", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        pressChar(ui.window, '/');
        typeText(ui.window, "2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        settle(ui.window);
        click(ui.window, named(ui.root, "searchClearButton"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 648, kWorkerMs);
        settle(ui.window);
        typeText(ui.window, "dogs");
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("dogs"));
    }

    // The same with another search on its way, which clearing ends too.
    void clearingTheSearchWhileAnotherRunsKeepsTheKeyboard() {
        UiHarness ui;
        QVERIFY(ui.init("search-clear-running", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.makeIndex();
        pressChar(ui.window, '/');
        typeText(ui.window, "2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        settle(ui.window);
        worker.hold(true);
        pressChar(ui.window, '/');
        typeText(ui.window, " dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->search()->isRunning(), kWorkerMs);
        click(ui.window, named(ui.root, "searchClearButton"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 648, kWorkerMs);
        settle(ui.window);
        typeText(ui.window, "cats");
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("cats"));
    }

    // #478: the exact place, known only once its photo has loaded, doesn't pull back a grid that was
    // scrolled in the meantime.
    void aLatePlaceLeavesAScrolledGridAlone() {
        UiHarness ui;
        QVERIFY(ui.init("late-place", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        auto *grid = named(ui.root, "gridList");
        const auto top = [&] {
            int row = -1;
            QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row), Q_ARG(qreal, 16.0),
                                      Q_ARG(qreal, grid->property("contentY").toReal() + 8));
            return row;
        };
        emit ui.backend->navigationPositionRequested(20, 0, 0, false, 0);
        settle(ui.window);
        QCOMPARE(top(), 20);
        emit ui.backend->navigationPositionRequested(22, 0, 0, false, 0, true);
        settle(ui.window);
        QCOMPARE(top(), 22);
        wheel(ui.window, grid, 120);
        QTRY_VERIFY(top() < 22);
        emit ui.backend->navigationPositionRequested(24, 0, 0, false, 0, true);
        settle(ui.window);
        QVERIFY(top() < 22);
    }

    // #478: Escape after a search puts the grid back to the pixel, also with a row half scrolled out.
    void escapeRestoresTheScrollOffset_data() {
        QTest::addColumn<QString>("view");
        QTest::addColumn<QString>("mode");
        QTest::addColumn<int>("past"); // pixels scrolled on after the keys
        for (const char *mode : {"days", "all"}) {
            for (int past : {0, 37, 90}) {
                QTest::addRow("all photos, %s, %d", mode, past) << "all" << mode << past;
                QTest::addRow("recent, %s, %d", mode, past) << "recent" << mode << past;
            }
        }
    }
    void escapeRestoresTheScrollOffset() {
        QFETCH(QString, view);
        QFETCH(QString, mode);
        QFETCH(int, past);
        UiHarness ui;
        QVERIFY(ui.init("search-offset", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir) && makeAllRecent(dataDir);
        }));
        ui.backend->setGridGranularity(mode);
        ui.backend->setView(view);
        // Wait for the view's own catalog read (e.g. "recent") to finish before scrolling:
        // "all" already has 648 photos and the same top tile, so totalCount alone can pass early (#794).
        QTRY_VERIFY(!ui.backend->isReadingCatalog() && ui.backend->totalCount() == 648);
        auto *grid = named(ui.root, "gridList");
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        settle(ui.window);
        SearchWorker worker(ui.dir.filePath("data"));
        pressKey(ui.window, Qt::Key_PageDown);
        pressKey(ui.window, Qt::Key_PageDown);
        pressKey(ui.window, Qt::Key_Right);
        settle(ui.window);
        grid->setProperty("contentY", grid->property("contentY").toReal() + past);
        settle(ui.window);
        const int focused = ui.backend->focusedIndex();
        // contentY itself may be counted from elsewhere after the photos were replaced.
        const auto place = [&] {
            auto *tile = ui.visibleTile(ui.backend->rowModel()->compositeKeyAt(focused));
            return tile ? tile->mapToItem(grid, QPointF()) : QPointF(-1e6, -1e6);
        };
        const QPointF before = place();
        QVERIFY(before.y() > -1000 && !grid->property("atYBeginning").toBool());
        pressChar(ui.window, '/');
        typeText(ui.window, "2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->totalCount() > 0 && ui.backend->totalCount() < 648, kWorkerMs);
        settle(ui.window);
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), view);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->isReadingCatalog() && ui.backend->totalCount() == 648, kWorkerMs);
        settle(ui.window);
        QCOMPARE(ui.backend->focusedIndex(), focused);
        QCOMPARE(place(), before);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #932: from each menu of a photo, those most like it, and back to it.
    void similarPhotosFromTheMenus_data() {
        QTest::addColumn<QString>("from");
        QTest::newRow("a photo in the grid") << "grid";
        QTest::newRow("the photo in the viewer") << "viewer";
        QTest::newRow("More in the viewer") << "more";
    }
    void similarPhotosFromTheMenus() {
        QFETCH(QString, from);
        UiHarness ui;
        std::unique_ptr<SearchWorker> index; // there before the window
        QVERIFY(ui.init("similar-" + from, "en", false, [&](const QString &dataDir, const QString &rootDir) {
            index = std::make_unique<SearchWorker>(dataDir);
            return seedMultiYearCatalog(dataDir, rootDir);
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker &worker = *index;
        // As close to 0.6 as they are like the photo.
        worker.find({"2020-05-0", "2019-03-0", "2018-01-5", "2026-11-3", "2026-12-1"}, {0.9, 0.58, 0.1, 0.7, 0.6});
        const QStringList like{"icloud|2019-03-0", "icloud|2026-11-3", "icloud|2020-05-0", "icloud|2018-01-5"};
        const QString photo = "icloud|2026-12-1";
        auto *menu = ui.window->findChild<QObject *>("contextMenu");
        QVERIFY(menu);
        QQuickItem *tile = nullptr;
        QTRY_VERIFY((tile = ui.visibleTile(photo)));
        if (from != "grid") {
            ui.backend->openViewer(ui.backend->rowModel()->indexForKey(photo));
            QTRY_VERIFY(ui.backend->viewerOpen());
            QTRY_VERIFY(named(ui.root, "viewerImage") && named(ui.root, "viewerImage")->property("showingCurrent").toBool());
        }
        settle(ui.window);
        if (from == "more")
            click(ui.window, named(ui.root, "viewerMoreButton"));
        else
            rightClick(ui.window, from == "grid" ? tile : named(ui.root, "viewerCanvas"));
        QTRY_VERIFY(menu->property("opened").toBool());
        settle(ui.window);
        QVERIFY(!ui.backend->existingSearch()); // the menu has asked for nothing
        auto *item = named(ui.root, "contextMenuItem_findSimilar");
        QVERIFY(item && item->isVisible() && item->isEnabled());
        QCOMPARE(QAccessible::queryAccessibleInterface(item)->text(QAccessible::Name), QString("Find Similar Photos"));
        ui.snapshot("menu");
        click(ui.window, item);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QCOMPARE(shownKeys(ui), like);
        QTRY_VERIFY(!ui.backend->viewerOpen() && ui.visibleTile(like[0]));
        QTRY_COMPARE(middleOf(ui, like[0]), QColor("#d02040")); // the one red photo first
        QCOMPARE(textOf(ui, "photoCountLabel"), QString("4 items"));

        // The chip has the photo's picture, and nothing of it is typed.
        QQuickItem *chip = nullptr;
        QTRY_VERIFY((chip = named(ui.root, "searchChip0")));
        QCOMPARE(QAccessible::queryAccessibleInterface(chip)->text(QAccessible::Name), QString("Similar to this photo"));
        auto *picture = named(chip, "searchChipPicture");
        QVERIFY(picture);
        QTRY_COMPARE(pixelAt(ui, picture, {picture->width() / 2, picture->height() / 2}), QColor("#208050"));
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString());
        ui.snapshot("found");

        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        if (from == "grid") {
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), photo);
            QTRY_VERIFY(ringed(ui, photo));
        } else {
            QTRY_VERIFY(ui.backend->viewerOpen());
            QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), photo);
        }
        QCOMPARE(worker.asked(), QStringList());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #932: other parts beside the photo, the chip taken away by keyboard, and the photos it isn't offered for.
    void similarPhotosChipAndWhereItIsOffered() {
        UiHarness ui;
        std::unique_ptr<SearchWorker> index; // there before the window
        QVERIFY(ui.init("similar-chip", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            index = std::make_unique<SearchWorker>(dataDir);
            return seedMultiYearCatalog(dataDir, rootDir);
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker &worker = *index;
        worker.find({"2019-03-0", "2019-03-1", "2018-01-5", "2026-12-1"}, {0.7, 0.1, 0.9, 0.6});
        auto *menu = ui.window->findChild<QObject *>("contextMenu");
        const auto offered = [&](QQuickItem *tile) {
            rightClick(ui.window, tile);
            [&] { QTRY_VERIFY(menu->property("opened").toBool()); }();
            settle(ui.window);
            auto *item = named(ui.root, "contextMenuItem_findSimilar");
            const bool there = item && item->isVisible();
            pressKey(ui.window, Qt::Key_Escape);
            [&] { QTRY_VERIFY(!menu->property("visible").toBool()); }();
            return there;
        };
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-1"));
        settle(ui.window);
        QVERIFY(offered(ui.visibleTile("icloud|2026-12-2"))); // whether it was indexed takes a read to know
        click(ui.window, ui.visibleTile("icloud|2026-12-1"), Qt::ControlModifier);
        click(ui.window, ui.visibleTile("icloud|2026-12-2"), Qt::ControlModifier);
        QTRY_VERIFY(ui.backend->selectedCount() > 1);
        QVERIFY(!offered(ui.visibleTile("icloud|2026-12-1"))); // for one photo only
        ui.backend->clearSelection();

        ui.backend->findSimilar("icloud|2026-12-1");
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QCOMPARE(shownKeys(ui), QStringList({"icloud|2019-03-0", "icloud|2018-01-5", "icloud|2019-03-1"}));
        // A year beside it, and gone again with Backspace; then the photo, which leaves no words.
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_End);
        typeText(ui.window, "2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shownKeys(ui), QStringList({"icloud|2019-03-0", "icloud|2019-03-1"}), kWorkerMs);
        auto *chips = named(ui.root, "searchChips");
        QTRY_COMPARE(chips->property("count").toInt(), 2);
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_End);
        pressKey(ui.window, Qt::Key_Backspace);
        QTRY_COMPARE(chips->property("count").toInt(), 1);
        auto *input = named(ui.root, "searchInput");
        QCOMPARE(input->property("text").toString(), QString("2019"));
        pressKey(ui.window, Qt::Key_Home);
        pressKey(ui.window, Qt::Key_Backspace);
        QTRY_COMPARE(chips->property("count").toInt(), 0);
        QCOMPARE(input->property("text").toString(), QString("2019"));
        QCOMPARE(worker.asked(), QStringList());
        // A year turned back into text is a description, which has an order of its own, with that photo in it.
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(shownKeys(ui), QStringList({"icloud|2018-01-5", "icloud|2019-03-0", "icloud|2026-12-1", "icloud|2019-03-1"}), kWorkerMs);
        QCOMPARE(worker.asked().size(), 1);

        // One the index doesn't have: a line says so, with what to do about it.
        ui.backend->findSimilar("icloud|2026-12-2");
        QTRY_COMPARE_WITH_TIMEOUT(textOf(ui, "searchStateTitle"), QString("This photo isn\u2019t indexed yet"), kWorkerMs);
        QCOMPARE(ui.backend->totalCount(), 0);
        settle(ui.window);
        QCOMPARE(textOf(ui, "searchStateText"), QString());
        auto *more = named(ui.root, "searchStateIndexButton");
        QVERIFY(more && more->isVisible());
        QCOMPARE(more->property("text").toString(), QString("Index More Photos\u2026"));
        ui.snapshot("not-indexed");
        QCOMPARE(worker.asked().size(), 1); // not for this one
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void searchSaysWhyThereAreNoPhotos_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("heading");
        QTest::addColumn<bool>("command");
        QTest::newRow("no index") << "index_missing" << "Your photos aren\u2019t indexed yet" << true;
        QTest::newRow("faces not looked for") << "faces_missing" << "Your photos haven\u2019t been indexed for faces yet" << true;
        QTest::newRow("nothing found") << "" << "No photos match" << false;
        QTest::newRow("failed") << "internal" << "Couldn\u2019t search your photos" << false;
    }
    void searchSaysWhyThereAreNoPhotos() {
        QFETCH(QString, code);
        QFETCH(QString, heading);
        QFETCH(bool, command);
        UiHarness ui;
        QVERIFY(ui.init("search-state", "en", true, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        if (code.isEmpty())
            worker.find({});
        else
            worker.fail(code, 70);
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QQuickItem *title = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((title = named(ui.root, "searchStateTitle")) && title->isVisible(), kWorkerMs);
        QCOMPARE(title->property("text").toString(), heading);
        QVERIFY(!named(ui.root, "emptyState")->isVisible());
        QCOMPARE(named(ui.root, "photoCountLabel")->isVisible(), code.isEmpty());
        settle(ui.window);
        ui.snapshot("state-" + (code.isEmpty() ? QString("none") : code));
        auto *copy = named(ui.root, "searchStateCopy");
        QCOMPARE(copy && copy->isVisible(), command);
        if (command) {
            click(ui.window, copy);
            QCOMPARE(QGuiApplication::clipboard()->text(), QString("chitra index"));
        }
        // The log, by keyboard from the field, where D is a letter.
        auto *diagnostics = named(ui.root, "searchStateDiagnostics");
        QCOMPARE(diagnostics && diagnostics->isVisible(), code == "internal");
        if (code == "internal") {
            for (int i = 0; i < 20 && !diagnostics->hasActiveFocus(); ++i)
                pressKey(ui.window, Qt::Key_Tab);
            QVERIFY(diagnostics->hasActiveFocus());
            pressKey(ui.window, Qt::Key_Return);
            auto *dialog = ui.engine.rootObjects().constFirst()->findChild<QObject *>("debugDialog");
            QTRY_VERIFY_WITH_TIMEOUT(dialog && dialog->property("opened").toBool(), kWorkerMs);
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), kWorkerMs);
            pressChar(ui.window, '/');
        }
        // Enter left the field when something went wrong; "/" is back in it, to change the search.
        if (!named(ui.root, "searchInput")->hasActiveFocus())
            pressChar(ui.window, '/');
        QTRY_VERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        clearSearch(ui.window, ui.root);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #478: opened from People, a person without photos leads back there, and there is nothing to reword.
    void aPersonWithoutPhotosSaysWhereEscapeGoes_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("heading");
        QTest::addColumn<QString>("explanation");
        QTest::newRow("none found") << "" << "No photos match" << "John Adams wasn\u2019t found in any photo indexed so far.";
        QTest::newRow("no picture") << "no_face_crops" << "Can\u2019t recognize John Adams yet"
                                    << "Chitra needs this person’s face picture from iCloud. It arrives as your library syncs.";
    }
    void aPersonWithoutPhotosSaysWhereEscapeGoes() {
        QFETCH(QString, code);
        QFETCH(QString, heading);
        QFETCH(QString, explanation);
        UiHarness ui;
        QVERIFY(ui.init("person-none", "en", true, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600);
        worker.find({});
        if (code.isEmpty())
            worker.faces("p-adams", {});
        else
            QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE face_crops SET cached = 0;"));
        const auto text = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "person_p-adams"), kWorkerMs);
        settle(ui.window);
        click(ui.window, named(ui.root, "person_p-adams"));
        QTRY_COMPARE_WITH_TIMEOUT(text("searchStateTitle"), heading, kWorkerMs);
        QCOMPARE(text("searchStateText"), explanation);
        QCOMPARE(text("searchStateEscape"), QString("Press Esc to go back to People."));
        settle(ui.window);
        ui.snapshot(code.isEmpty() ? "none" : "no-picture");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);

        // From the photos the same search leads back to them, and more words can be taken away.
        click(ui.window, named(ui.root, "navAll"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        pressChar(ui.window, '/');
        typeText(ui.window, "john adams dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(text("searchStateEscape"), QString("Press Esc to go back to your photos."), kWorkerMs);
        if (code.isEmpty())
            QCOMPARE(text("searchStateText"), QString("Try other words, or remove a part of the search."));
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #478: offline, what is on this computer can be looked at all the same, and the sheet says what isn't.
    void moreOfThisComputersPhotosOffline() {
        UiHarness ui;
        QVERIFY(ui.init("index-more-local", "en", true, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600);
        worker.status({{"index", "ok"}, {"provider", "cuda"}, {"gpu_runtime_downloaded", true}, {"pending", 3},
                       {"faces", QJsonObject{{"waiting", 7000}, {"needs_larger", 7000}}}});
        worker.build({});
        click(ui.window, named(ui.root, "navPeople"));
        QQuickItem *button = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((button = named(ui.root, "peopleIndexButton")) && button->isVisible(), kWorkerMs);
        settle(ui.window);
        click(ui.window, button);
        auto *dialog = ui.window->findChild<QObject *>("indexDialog");
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("opened").toBool(), kWorkerMs);
        auto *sheet = dialog->property("contentItem").value<QQuickItem *>();
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, "indexSheetOffline"), kWorkerMs);
        QCOMPARE(named(sheet, "indexSheetOffline")->property("text").toString(),
                 QString("No photos are downloaded this time, because iCloud is offline or signed out."));
        QVERIFY(named(sheet, "indexSheetWhat"));
        QVERIFY(!named(sheet, "indexSheetFetch") && !named(sheet, "indexSheetLeft"));
        QVERIFY(!named(sheet, "indexSheetGpu")); // what the graphics card needs is here
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, "indexStartButton")->hasActiveFocus(), kWorkerMs);
        settle(ui.window);
        ui.snapshot("sheet");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->noticeMessage(),
                                  QString("The photos on this computer are indexed. The rest need iCloud, which is offline or signed out."), kWorkerMs);
        QCOMPARE(ui.backend->errorMessage(), QString());
        QVERIFY(worker.asked().contains("index --json"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #993: once all else is done, what Start does is read the text in the rest of the photos, which takes longer than new photos do.
    void theRestOfThePhotosTextIsNotNewPhotos() {
        UiHarness ui;
        QVERIFY(ui.init("index-rest", "en", true, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600);
        auto *dialog = ui.window->findChild<QObject *>("indexDialog");
        struct Case {
            int pending, others;
            bool newPhotos, rest;
        };
        for (const Case &one : {Case{0, 40, false, true}, Case{3, 40, true, true}, Case{3, 0, true, false}}) {
            worker.status({{"index", "ok"}, {"provider", "cpu"}, {"pending", one.pending},
                           {"text", QJsonObject{{"waiting", one.others}, {"others", one.others}}}});
            QVERIFY(QMetaObject::invokeMethod(dialog, "ask", Q_ARG(QString, "faces")));
            QTRY_VERIFY_WITH_TIMEOUT(dialog->property("opened").toBool(), kWorkerMs);
            auto *sheet = dialog->property("contentItem").value<QQuickItem *>();
            QTRY_VERIFY_WITH_TIMEOUT(named(sheet, "indexStartButton")->isEnabled(), kWorkerMs);
            QCOMPARE(bool(named(sheet, "indexSheetWhat")), one.newPhotos);
            auto *rest = named(sheet, "indexSheetRest");
            QCOMPARE(bool(rest), one.rest);
            if (rest)
                QCOMPARE(rest->property("text").toString(),
                         QString("Chitra reads the text in the rest of your photos on this computer. This can take hours."));
            if (!one.newPhotos)
                ui.snapshot("sheet");
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!dialog->property("visible").toBool());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Whether the round picture on screen is this fixture's face, by its colours at some points.
    static bool showsFace(UiHarness &ui, const QString &person, const QString &fixture) {
        auto *cell = named(ui.root, qPrintable("person_" + person));
        auto *face = cell ? named(cell, "face") : nullptr;
        const QImage frame = grabScene(ui.window), crop(sourcePath("fixtures/portraits/crop-") + fixture + ".jpg");
        if (!face || frame.isNull() || crop.isNull())
            return false;
        const QImage small = crop.scaled(face->width(), face->width(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        const auto distance = [](const QColor &a, const QColor &b) {
            return qAbs(a.red() - b.red()) + qAbs(a.green() - b.green()) + qAbs(a.blue() - b.blue());
        };
        int off = 0;
        for (int x = 20; x < face->width() - 20; x += 8) {
            for (int y = 20; y < face->width() - 20; y += 8) {
                const QPointF at = face->mapToScene(QPointF(x, y)) * frame.devicePixelRatio();
                off += distance(frame.pixelColor(at.toPoint()), small.pixelColor(x, y)) > 60;
            }
        }
        const QPointF corner = face->mapToScene(QPointF(2, 2)) * frame.devicePixelRatio(); // the page shows there
        const QPointF beside = face->mapToScene(QPointF(-6, 2)) * frame.devicePixelRatio();
        return off <= 4 && distance(frame.pixelColor(corner.toPoint()), frame.pixelColor(beside.toPoint())) < 8;
    }

    // #466: People by keyboard. It appears once the numbers are known, a person's page is the
    // worker's photos by date, and going back is to the same place.
    void peopleByKeyboard() {
        UiHarness ui;
        QVERIFY(ui.init("people", "en", false, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600);
        worker.holdIndex(true);
        auto *row = named(ui.root, "navPeople");
        QVERIFY(row && row->isVisible());
        QCOMPARE(row->property("count").toInt(), 20); // the pet is not one of them
        auto *loader = named(ui.root, "peopleLoader");
        QVERIFY(!loader->property("active").toBool()); // nothing of it is loaded until it's used

        ui.window->resize(1100, 700);
        settle(ui.window);
        click(ui.window, row);
        QVERIFY(row->property("opening").toBool());
        QVERIFY(!ui.window->property("searchRunning").toBool()); // it is no search: the photos stay as they are
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(ui.visibleTile("icloud|2026-12-0"));
        QVERIFY(!loader->property("active").toBool());
        const auto searchBox = [&] {
            auto *box = named(ui.root, "searchBox");
            return box->mapRectToScene(QRectF(0, 0, box->width(), box->height()));
        };
        const QRectF boxBefore = searchBox();
        pressKey(ui.window, Qt::Key_Escape); // not now
        QVERIFY(!row->property("opening").toBool());
        row->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return); // by keyboard, too
        QVERIFY(row->property("opening").toBool());
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
        auto *grid = named(ui.root, "peopleGrid");
        QVERIFY(grid && grid->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(grid->hasActiveFocus(), kWorkerMs);
        settle(ui.window);
        QVERIFY(!row->property("opening").toBool());
        QCOMPARE(searchBox().topRight(), boxBefore.topRight());
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("People"));
        QVERIFY(!named(ui.root, "photoCountLabel")->isVisible());
        QVERIFY(!named(ui.root, "emptyState")->isVisible());
        QVERIFY(!named(ui.root, "scrubberRail")->isVisible());
        QCOMPARE(named(ui.root, "peopleNote")->property("text").toString(), QString("Indexed 600 of 648 photos for faces so far"));
        const auto text = [&](const char *person, const char *part) {
            auto *cell = named(ui.root, qPrintable(QStringLiteral("person_%1").arg(person)));
            auto *item = cell ? named(cell, part) : nullptr;
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };
        QCOMPARE(text("p-adams", "name"), QString("John Adams"));
        QCOMPARE(text("p-adams", "count"), QString("640 photos"));
        QVERIFY(!named(ui.root, "person_rex"));
        QTRY_VERIFY_WITH_TIMEOUT(showsFace(ui, "p-adams", "adams"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(showsFace(ui, "p-jefferson", "jefferson"), kWorkerMs);
        QVERIFY(!showsFace(ui, "p-adams", "jefferson"));
        QCOMPARE(text("p-adams", "initial"), QString());
        QCOMPARE(text("q01", "initial"), QString("Q")); // no picture
        ui.snapshot("grid");

        // Arrows, Home and End; the keys do nothing to the photos meanwhile.
        const auto current = [&] { return ui.backend->people()->property("focused").toString(); };
        const int columns = grid->property("columns").toInt();
        QVERIFY(columns > 2);
        pressKey(ui.window, Qt::Key_Right);
        QCOMPARE(current(), QString("p-jefferson"));
        pressKey(ui.window, Qt::Key_Left);
        pressKey(ui.window, Qt::Key_Left); // the first already
        QCOMPARE(current(), QString("p-adams"));
        pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(current(), QStringLiteral("q%1").arg(columns - 1, 2, 10, QLatin1Char('0')));
        pressKey(ui.window, Qt::Key_Up);
        QCOMPARE(current(), QString("p-adams"));
        pressChar(ui.window, 'X');
        QCOMPARE(ui.backend->selectedCount(), 0);
        pressKey(ui.window, Qt::Key_End);
        QCOMPARE(current(), QString("p-lost")); // no number: last
        QTRY_VERIFY_WITH_TIMEOUT(grid->property("contentY").toReal() > 0, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(text("p-lost", "initial"), QString("\u00c9"), kWorkerMs); // its file is gone
        QCOMPARE(text("p-lost", "count"), QString());
        pressKey(ui.window, Qt::Key_Left);
        QCOMPARE(current(), QString("p-washington"));
        QCOMPARE(text("p-washington", "count"), QString("1 photo"));
        QTRY_VERIFY_WITH_TIMEOUT(showsFace(ui, "p-washington", "washington"), kWorkerMs);
        const qreal scrolled = grid->property("contentY").toReal();
        auto *cell = named(ui.root, "person_p-washington");
        QAccessibleInterface *spoken = QAccessible::queryAccessibleInterface(cell);
        QCOMPARE(spoken->text(QAccessible::Name), QString("George Washington"));
        QCOMPARE(spoken->text(QAccessible::Description), QString("1 photo"));
        QCOMPARE(spoken->role(), QAccessible::ListItem);

        // His photos, by date, with the timeline. People stays until then.
        worker.faces("p-washington", {"2018-01-5", "2026-12-0", "2019-03-2"});
        worker.holdIndex(true);
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(ui.backend->activeView(), QString("people"));
        QVERIFY(ui.window->property("searchRunning").toBool());
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-2"), kWorkerMs);
        settle(ui.window);
        QVERIFY(!grid->isVisible());
        QStringList shown;
        for (int i = 0; i < ui.backend->totalCount(); ++i)
            shown << ui.backend->rowModel()->compositeKeyAt(i);
        QCOMPARE(shown, QStringList({"icloud|2026-12-0", "icloud|2019-03-2", "icloud|2018-01-5"}));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "scrubberRail")->isVisible(), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        auto *note = named(ui.root, "byFaceNote");
        QVERIFY(note->isVisible());
        QVERIFY(note->property("text").toString().startsWith("Matched by face"));
        QVERIFY(note->mapToScene(QPointF(0, note->height())).y() <= named(ui.root, "gridArea")->mapToScene(QPointF()).y()); // over no photo
        QCOMPARE(named(ui.root, "searchChips")->property("count").toInt(), 1);
        ui.snapshot("person");
        QCOMPARE(ui.backend->focusedIndex(), 0);
        pressKey(ui.window, Qt::Key_Right); // the grid has the keys
        QCOMPARE(ui.backend->focusedIndex(), 1);

        // Esc: the same person, at the same place. So do Alt+Left and Alt+Right.
        const auto back = [&] {
            return ui.backend->activeView() == "people" && grid == named(ui.root, "peopleGrid") && grid->hasActiveFocus()
                && current() == "p-washington" && grid->property("contentY").toReal() == scrolled;
        };
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(back(), kWorkerMs);
        QVERIFY(showsFace(ui, "p-washington", "washington"));
        pressKey(ui.window, Qt::Key_Right, Qt::AltModifier);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 3, kWorkerMs);
        QCOMPARE(ui.backend->activeView(), QString("search"));
        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_VERIFY_WITH_TIMEOUT(back(), kWorkerMs);

        // "/" searches from here, and Esc from the field comes back to People, as does Enter with nothing typed.
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchInput")->hasActiveFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QTest::qWait(50);
        QCOMPARE(ui.backend->activeView(), QString("people"));
        QTRY_VERIFY_WITH_TIMEOUT(back(), kWorkerMs);
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchInput")->hasActiveFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(back(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        QVERIFY(!loader->property("active").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        // The view is gone, but not the place in it.
        pressKey(ui.window, Qt::Key_Right, Qt::AltModifier);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleGrid") && named(ui.root, "peopleGrid")->hasActiveFocus(), kWorkerMs);
        settle(ui.window);
        QCOMPARE(named(ui.root, "peopleGrid")->property("contentY").toReal(), scrolled);
        QCOMPARE(ui.backend->people()->property("focused").toString(), QString("p-washington"));
        QCOMPARE(worker.asked(), QStringList()); // no process, all this time (#560)
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void peopleByMouseAndWithoutAnIndex() {
        UiHarness ui;
        QVERIFY(ui.init("people-no-index", "en", true, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.fail("faces_missing", 18);
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
        settle(ui.window);
        auto *grid = named(ui.root, "peopleGrid");
        QCOMPARE(grid->property("count").toInt(), 20); // by name
        QCOMPARE(ui.backend->people()->people().first().toMap()["id"].toString(), QString("p-washington"));
        QTRY_VERIFY_WITH_TIMEOUT(showsFace(ui, "p-washington", "washington"), kWorkerMs);
        QVERIFY(!named(named(ui.root, "person_p-washington"), "count")->property("text").toString().contains("photo"));
        auto *note = named(ui.root, "peopleNote");
        QVERIFY(note->isVisible());
        QCOMPARE(note->property("text").toString(), QString("Your photos haven\u2019t been indexed for faces yet"));
        auto *copy = named(ui.root, "peopleCopy");
        QVERIFY(copy->isVisible());
        QVERIFY(note->mapToScene(QPointF(0, note->height())).y() <= grid->mapToScene(QPointF()).y());
        click(ui.window, copy);
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("chitra index"));
        ui.snapshot("grid");

        // By mouse, and unsure: it says so instead.
        waylandWheel(ui.window, grid, -1);
        QTRY_VERIFY_WITH_TIMEOUT(grid->property("contentY").toReal() > 0, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!grid->property("moving").toBool(), kWorkerMs);
        settle(ui.window);
        QVERIFY(QMetaObject::invokeMethod(grid, "positionViewAtBeginning"));
        settle(ui.window);
        worker.find({});
        worker.faces("p-washington", {"2019-03-2"}, 0.48);
        click(ui.window, named(named(ui.root, "person_p-washington"), "face"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "byFaceNote")->property("text").toString().startsWith("These are weak matches"), kWorkerMs);
        // Forward and back with the view unloaded in between.
        ui.backend->setView("all");
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 648, kWorkerMs);
        QVERIFY(!named(ui.root, "byFaceNote")->isVisible());
        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 1, kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleGrid") && named(ui.root, "peopleGrid")->hasActiveFocus(), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void peopleReadRightToLeft() {
        UiHarness ui;
        QVERIFY(ui.init("people-ar", "ar", false, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600);
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
        settle(ui.window);
        const auto x = [&](const char *person) { return named(ui.root, person)->mapToScene(QPointF()).x(); };
        QVERIFY(x("person_p-adams") > x("person_p-jefferson"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleGrid")->hasActiveFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Left);
        QCOMPARE(ui.backend->people()->property("focused").toString(), QString("p-jefferson"));
        ui.snapshot("grid");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #467: a search that found nothing offers more photos where that can help: for text and people.
    void searchWithoutPhotosOffersMore_data() {
        QTest::addColumn<QString>("query");
        QTest::addColumn<bool>("offers");
        QTest::newRow("text") << "\"receipt\"" << true;
        QTest::newRow("a person") << "John Adams" << true;
        QTest::newRow("a description") << "dogs" << false;
        QTest::newRow("a date") << "1987" << false;
    }

    void searchWithoutPhotosOffersMore() {
        QFETCH(QString, query);
        QFETCH(bool, offers);
        UiHarness ui;
        QVERIFY(ui.init("search-more", "en", false, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({});
        worker.faces("p-adams", {});
        pressChar(ui.window, '/');
        typeText(ui.window, query);
        pressKey(ui.window, Qt::Key_Return);
        QQuickItem *title = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((title = named(ui.root, "searchStateTitle")) && title->isVisible(), kWorkerMs);
        auto *button = named(ui.root, "searchStateIndexButton");
        QCOMPARE(button && button->isVisible(), offers);
        QVERIFY(!named(ui.root, "searchStateCopy")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #467: People that were looked for in a part of the library offers more, says how much that is,
    // needs iCloud for it, can be stopped from the cloud, and counts again.
    void peopleLookAtMorePhotos_data() {
        QTest::addColumn<bool>("online");
        QTest::newRow("online") << true;
        QTest::newRow("offline") << false;
    }

    void peopleLookAtMorePhotos() {
        QFETCH(bool, online);
        QTemporaryDir script;
        UiHarness ui;
        QVERIFY(ui.init(online ? "index-more" : "index-more-offline", "en", true, seedPeopleCatalog,
                        online ? signOutSidecar(script.path()) : QString(), online));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        if (online)
            QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600);
        worker.status({{"index", "ok"}, {"provider", "cuda"},
                       {"faces", QJsonObject{{"waiting", 7000}, {"needs_larger", 7000}}}});
        worker.build({QJsonObject{{"event", "progress"}, {"stage", "fetch"}, {"done", 20}, {"total", 5000}}});
        worker.holdBuild(true);
        click(ui.window, named(ui.root, "navPeople"));
        QQuickItem *button = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((button = named(ui.root, "peopleIndexButton")) && button->isVisible(), kWorkerMs);
        QCOMPARE(button->property("text").toString(), QString("Index More Photos…"));
        settle(ui.window);
        for (int i = 0; i < 40 && !button->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(button->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        auto *dialog = ui.window->findChild<QObject *>("indexDialog");
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("opened").toBool(), kWorkerMs);
        auto *sheet = dialog->property("contentItem").value<QQuickItem *>();
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, online ? "indexSheetFetch" : "indexSheetOffline"), kWorkerMs);
        QCOMPARE(bool(named(sheet, "indexSheetOffline")), !online);
        QCOMPARE(bool(named(sheet, "indexSheetFetch")), online); // no promise that can't be kept
        if (online) {
            QCOMPARE(named(sheet, "indexSheetFetch")->property("text").toString(),
                     QString("Downloads thumbnails of 5,000 photos from iCloud, about 500 MB, to find faces."));
            QCOMPARE(named(sheet, "indexSheetLeft")->property("text").toString(), QString("2,000 more are left for another time."));
            // An index made with --cpu hasn't got what the graphics card needs.
            QVERIFY(named(sheet, "indexSheetGpu"));
            QVERIFY(named(sheet, "indexSheetGpu")->property("text").toString().contains("up to 2.4 GB"));
        }
        QCOMPARE(named(sheet, "indexStartButton")->isEnabled(), online);
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, online ? "indexStartButton" : "indexCancelButton")->hasActiveFocus(), kWorkerMs);
        settle(ui.window);
        ui.snapshot("sheet");
        const int asked = worker.asked().size();
        pressKey(ui.window, Qt::Key_Return);
        if (!online) { // Return is Cancel's
            QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), kWorkerMs);
            QVERIFY(!ui.backend->isIndexRunning());
            QCOMPARE(worker.asked().size(), asked);
            return;
        }
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(named(ui.root, "peopleIndexStatus")->property("text").toString(), QString("Downloading photos to index: 20 of 5,000"), kWorkerMs);
        QCOMPARE(worker.asked().last(), QString("index --json --fetch-thumbnails --fetch-limit 5000"));
        settle(ui.window);
        // One count at a time: People's own, of other photos, comes back when the run ends.
        QVERIFY(named(ui.root, "peopleIndexStatus")->isVisible());
        QVERIFY(!named(ui.root, "peopleNote")->isVisible());
        ui.snapshot("running");
        worker.people(peopleCounts(), 620);
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, named(ui.root, "syncStatusButton"));
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        auto *stop = popup->findChild<QQuickItem *>("indexStopAction");
        for (int i = 0; i < 10 && !stop->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Down);
        QVERIFY(stop->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->isIndexRunning(), kWorkerMs);
        QCOMPARE(worker.stopped(), 1);
        QCOMPARE(ui.backend->noticeMessage(), QString("Stopped. Your progress is saved."));
        QTRY_COMPARE_WITH_TIMEOUT(named(ui.root, "peopleNote")->property("text").toString(), QString("Indexed 620 of 648 photos for faces so far"), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The field fits beside the bar's other controls at any width and in either direction.
    void searchFieldFitsTheToolbar_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<int>("width");
        for (const char *language : {"en", "ar", "de"}) {
            for (const int width : {1500, 1000, 640})
                QTest::addRow("%s-%d", language, width) << QString(language) << width;
        }
    }
    void searchFieldFitsTheToolbar() {
        QFETCH(QString, language);
        QFETCH(int, width);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("search-fit-%1-%2").arg(language).arg(width), language, false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        if (width < 700)
            ui.window->setProperty("sidebarOpen", false);
        ui.window->resize(width, 700);
        QTRY_COMPARE(ui.root->width(), qreal(width));
        // Down to where the field has no room: how wide that is depends on the font, and the QA
        // runner's empty home folder has another one than a desktop.
        if (language == "de" && width == 640) {
            settle(ui.window);
            while (named(ui.root, "searchBox")->width() >= 90) {
                QVERIFY(width > 300);
                ui.window->resize(width -= 20, 700);
                QTRY_COMPARE(ui.root->width(), qreal(width));
                settle(ui.window);
            }
        }
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2"});
        const auto rect = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->mapRectToScene(QRectF(0, 0, item->width(), item->height())) : QRectF();
        };
        const auto fits = [&](const QStringList &others) {
            settle(ui.window);
            const QRectF box = rect("searchBox");
            QVERIFY(box.width() >= 34);
            QVERIFY(box.left() >= 0 && box.right() <= width);
            for (const QString &other : others)
                QVERIFY2(!rect(qPrintable(other)).intersects(box), qPrintable(other));
        };
        const QStringList buttons{"gridInfoButton"};
        const QStringList title{"viewHeading", "photoCountLabel"};
        const QStringList all = QStringList{"granularitySwitcher"} + title + buttons;
        fits(all);
        // Where the field has no room, the magnifying glass is a button, also once it was used.
        const auto button = [&]() -> QAccessibleInterface * {
            QList<QAccessibleInterface *> open{QAccessible::queryAccessibleInterface(ui.window)};
            while (!open.isEmpty()) {
                QAccessibleInterface *item = open.takeFirst();
                if (item && item->object() && item->object()->objectName() == "searchBox")
                    return item;
                for (int i = 0; item && i < item->childCount(); ++i)
                    open << item->child(i);
            }
            return nullptr;
        };
        QVERIFY(button());
        const qreal resting = rect("searchBox").width();
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(rect("searchBox").width() >= qMax(resting, 200.0), kWorkerMs);
        fits(title + buttons);
        ui.snapshot("focused");
        typeText(ui.window, "dogs 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 1, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!named(ui.root, "searchInput")->hasActiveFocus(), kWorkerMs);
        fits(title + buttons);
        ui.snapshot("results");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        settle(ui.window);
        const bool room = named(ui.root, "searchFieldLoader")->isVisible();
        QCOMPARE(room, resting >= 90);
        if (language == "de" && width <= 640)
            QVERIFY(!room);
        QCOMPARE(button() == nullptr, room);
        if (!room) {
            button()->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
            QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchInput")->hasActiveFocus(), kWorkerMs);
            QVERIFY(!button());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #494: at rest the bar has the title, the views, the search field and two icons.
    void quietTopBarAtRest_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QSize>("size");
        for (const char *language : {"en", "ar"}) {
            QTest::addRow("%s-wide", language) << QString(language) << QSize(1500, 800);
            QTest::addRow("%s-smallest", language) << QString(language) << QSize(720, 480);
        }
    }
    void quietTopBarAtRest() {
        QFETCH(QString, language);
        QFETCH(QSize, size);
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init(QStringLiteral("quiet-bar-%1-%2").arg(language).arg(size.width()), language, false,
                        seedMultiYearCatalog, script, true));
        QTRY_VERIFY(ui.backend->canUpload());
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size(), QSizeF(size));

        const bool wide = size.width() > 1000;
        verifyBar(ui, wide ? QStringList{"viewHeading", "photoCountLabel", "granularitySwitcher", "searchBox", "gridInfoButton", "importButton"}
                           : QStringList{"viewHeading", "photoCountLabel", "searchBox", "gridInfoButton", "importButton"});
        if (QTest::currentTestFailed())
            return;
        QVERIFY(named(ui.root, "granularitySwitcher")->isVisible()); // below the bar where it is narrow
        QVERIFY(!named(ui.root, "refreshButton"));
        QVERIFY(ui.snapshot("rest"));

        // Icons say what they do, and are really drawn.
        const auto name = [&](const char *button) {
            return QAccessible::queryAccessibleInterface(named(ui.root, button))->text(QAccessible::Name);
        };
        auto *info = named(ui.root, "gridInfoButton");
        auto *add = named(ui.root, "importButton");
        if (language == "en") {
            QCOMPARE(name("gridInfoButton"), QString("Get Info"));
            QCOMPARE(name("importButton"), QString("Import…"));
        }
        const auto ink = [&](QQuickItem *button) {
            const QImage icon = cropScene(grabScene(ui.window), sceneRect(button).toAlignedRect().adjusted(6, 6, -6, -6));
            int pixels = 0;
            for (int y = 0; y < icon.height(); ++y)
                for (int x = 0; x < icon.width(); ++x)
                    pixels += qAbs(icon.pixelColor(x, y).lightness() - icon.pixelColor(0, 0).lightness()) > 60;
            return pixels;
        };
        QTRY_VERIFY(ink(info) > 20);
        QTRY_VERIFY(ink(add) > 20);

        click(ui.window, info);
        QTRY_VERIFY(ui.backend->info()->property("open").toBool());
        QVERIFY(info->property("checked").toBool());
        QVERIFY(!info->hasActiveFocus()); // the keys stay with the photos
        const int focused = ui.backend->focusedIndex();
        pressKey(ui.window, Qt::Key_Right);
        QCOMPARE(ui.backend->focusedIndex(), focused + 1);
        if (language == "en")
            QCOMPARE(name("gridInfoButton"), QString("Hide Info"));
        click(ui.window, info);
        QTRY_VERIFY(!ui.backend->info()->property("open").toBool());

        ui.picker.nextFiles = {sourcePath("fixtures/cc0/001-matterhorn-sunset.jpg")};
        click(ui.window, add);
        QTRY_COMPARE(ui.backend->totalCount(), 649);
        // An icon's tooltip is its only visible name: it must not wait for a desktop theme
        // that turns hover on (#498).
        QTest::mouseMove(ui.window, sceneRect(info).center().toPoint());
        QTRY_VERIFY(info->property("hovered").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #494: the search field takes more of the bar while it is used, and leaves what is before it to the title and how
    // what is typed is read (#566).
    void searchFieldFillsTheBarWhileInUse_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<int>("width");
        QTest::newRow("en-wide") << QString("en") << 1500;
        QTest::newRow("ar-wide") << QString("ar") << 1500;
        QTest::newRow("en-smallest") << QString("en") << 720;
    }
    void searchFieldFillsTheBarWhileInUse() {
        QFETCH(QString, language);
        QFETCH(int, width);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("search-fills-%1-%2").arg(language).arg(width), language, false, seedOneNewPhoto));
        QVERIFY(keepNewPhotosUnseen(ui.window));
        QTRY_COMPARE(ui.backend->newPhotoCount(), 1);
        const int total = ui.backend->totalCount();
        ui.window->resize(width, 700);
        QTRY_COMPARE(ui.root->width(), qreal(width));
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2", "2018-01-5"});
        const bool wide = width > 1000;
        const bool rtl = language == "ar";
        auto *box = named(ui.root, "searchBox");
        auto *badge = named(ui.root, "newPhotosBadge");
        auto *switcher = named(ui.root, "granularitySwitcher");
        auto *area = named(ui.root, "gridArea");
        auto *heading = named(ui.root, "viewHeading");

        settle(ui.window);
        const qreal resting = box->width();
        if (wide)
            QCOMPARE(resting, 240.0);
        const QRectF title = sceneRect(heading);
        const qreal photosAt = area->mapToScene(QPointF()).y();
        auto *subBar = named(ui.root, "granularitySubBar"); // narrow: the views' buttons under the bar
        const qreal subBarHeight = subBar->isVisible() ? subBar->height() : 0;
        QCOMPARE(subBarHeight > 0, !wide);
        const auto atRest = [&] {
            // (After a click into the photos, once a second click of a double-click can't come any more.)
            QTRY_COMPARE(area->mapToScene(QPointF()).y(), photosAt);
            settle(ui.window);
            QCOMPARE(box->width(), resting);
            QVERIFY(badge->isVisible());
            QVERIFY(switcher->isVisible());
            QCOMPARE(sceneRect(heading), title);
        };
        // As wide whether it is typed in or over what was found, up to the first icon but for the bar's own spacing.
        qreal inUse = 0;
        const auto fills = [&](bool typing) {
            // The shelf under the bar while the field is in use (#697) moves the photos down by itself, and only by that.
            const qreal shelf = typing ? waitForSearchShelf(ui.window, ui.root) : 0;
            settle(ui.window);
            QVERIFY(!badge->isVisible());
            QVERIFY(!switcher->isVisible());
            auto *count = named(ui.root, "photoCountLabel");
            const QRectF before = sceneRect(count->isVisible() ? count : heading);
            const QRectF field = sceneRect(box);
            const QRectF icon = sceneRect(named(ui.root, "gridInfoButton"));
            const qreal lead = rtl ? before.left() - field.right() : field.left() - before.right();
            const qreal trail = rtl ? field.left() - icon.right() : icon.left() - field.right();
            QVERIFY2(lead >= (typing ? 100 : 0), qPrintable(QString::number(lead)));
            QVERIFY2(trail >= 0 && trail <= 12, qPrintable(QString::number(trail)));
            QVERIFY2(field.width() >= 200, qPrintable(QString::number(field.width())));
            if (inUse == 0)
                inUse = field.width();
            QCOMPARE(field.width(), inUse);
            // The field never moves the photos; the shelf takes the place of the views' buttons, which searching hides.
            QCOMPARE(area->mapToScene(QPointF()).y(), photosAt + (typing ? shelf - subBarHeight : 0));
        };
        atRest();
        if (QTest::currentTestFailed())
            return;

        // A click to type in it, and one elsewhere with nothing typed.
        click(ui.window, box);
        auto *input = named(ui.root, "searchInput");
        QTRY_VERIFY(input && input->hasActiveFocus());
        fills(true);
        if (QTest::currentTestFailed())
            return;
        QCOMPARE(sceneRect(heading), title);
        QVERIFY(ui.snapshot("focused"));
        click(ui.window, ui.visibleTile("icloud|2026-12-1"));
        QVERIFY(!input->hasActiveFocus());
        atRest();
        if (QTest::currentTestFailed())
            return;

        // The badge had the keyboard when the search hid it: it does not keep it.
        badge->forceActiveFocus(Qt::TabFocusReason);
        pressChar(ui.window, '/');
        QVERIFY(input->hasActiveFocus());
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 2, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        fills(false);
        if (QTest::currentTestFailed())
            return;
        QCOMPARE(input->property("text").toString(), QString("dogs"));
        click(ui.window, ui.visibleTile("icloud|2018-01-5"));
        fills(false);
        if (QTest::currentTestFailed())
            return;
        QVERIFY(ui.snapshot("results"));

        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QTRY_COMPARE(ui.backend->totalCount(), total);
        atRest();
        if (QTest::currentTestFailed())
            return;
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        const int focused = ui.backend->focusedIndex();
        pressKey(ui.window, Qt::Key_Right);
        QCOMPARE(ui.backend->focusedIndex(), focused + 1);

        // Its x clears it, and leaves the keyboard there for the next search.
        pressChar(ui.window, '/');
        typeText(ui.window, "cats");
        click(ui.window, named(ui.root, "searchClearButton"));
        QVERIFY(input->property("text").toString().isEmpty());
        QVERIFY(input->hasActiveFocus());
        clearSearch(ui.window, ui.root); // Esc closes the shelf (#697), and another leaves the field
        atRest();
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void searchBoxBoundsOnWideMonitor_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<int>("width");
        QTest::addColumn<int>("height");
        for (const char *lang : {"en", "ar"}) {
            QTest::addRow("%s-2080", lang) << QString(lang) << 2080 << 1386;
            QTest::addRow("%s-2560", lang) << QString(lang) << 2560 << 1440;
        }
    }
    void searchBoxBoundsOnWideMonitor() {
        QFETCH(QString, language);
        QFETCH(int, width);
        QFETCH(int, height);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("search-wide-%1-%2").arg(language).arg(width), language, false, seedNamesCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->resize(width, height);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(width, height));
        settle(ui.window);
        const qreal resting = sceneRect(named(ui.root, "searchBox")).width();
        QVERIFY2(resting > 240.0 && resting <= 380.0, qPrintable(QString::number(resting)));
        pressChar(ui.window, '/');
        typeText(ui.window, "rose");
        QTRY_VERIFY_WITH_TIMEOUT(!readingPieces(ui).isEmpty(), kWorkerMs);
        settle(ui.window);
        const qreal active = sceneRect(named(ui.root, "searchBox")).width();
        QVERIFY2(active >= resting && active <= 620.5, qPrintable(QString::number(active)));
        const QRectF bar = sceneRect(named(ui.root, "gridBar"));
        const QRectF line = sceneRect(named(ui.root, "searchReading"));
        const QRectF box = sceneRect(named(ui.root, "searchBox"));
        QVERIFY(bar.contains(line) && !line.intersects(box));
        const QRectF lead = sceneRect(named(ui.root, "searchReadingLead"));
        const QRectF last = sceneRect(readingPieces(ui).last());
        const bool rtl = language == "ar";
        QVERIFY(named(ui.root, "searchReadingLead")->isVisible());
        // Reading sits beside the search box rather than stranded across the wide bar.
        if (rtl)
            QVERIFY2(lead.left() > last.right() && last.left() >= box.right() - 0.5 && last.left() - box.right() < 40.0,
                     qPrintable(QStringLiteral("RTL reading gap=%1").arg(last.left() - box.right())));
        else
            QVERIFY2(lead.right() < last.left() && box.left() >= last.right() - 0.5 && box.left() - last.right() < 40.0,
                     qPrintable(QStringLiteral("LTR reading gap=%1").arg(box.left() - last.right())));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void peopleScalesAcrossMonitors() {
        UiHarness ui;
        QVERIFY(ui.init("people-scale", "en", false, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.fail("faces_missing", 18);
        ui.backend->setView("people");
        QQuickItem *view = nullptr;
        QQuickItem *grid = nullptr;
        QTRY_VERIFY((view = named(ui.root, "peopleView")) && (grid = named(view, "peopleGrid")) && grid->property("count").toInt() == 20);

        // Baseline 1440x900 keeps exact 104px face and 176px cell height.
        ui.window->resize(1440, 900);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(1440, 900));
        settle(ui.window);
        QCOMPARE(view->property("faceSize").toInt(), 104);
        QCOMPARE(grid->property("cellHeight").toInt(), 176);

        const auto facePic = [&]() -> QQuickItem * {
            auto *cell = named(grid, "person_p-washington");
            return cell ? named(cell, "picture") : nullptr;
        };
        QQuickItem *pic = nullptr;
        QTRY_VERIFY((pic = facePic()) != nullptr);
        const QSize decodeSize = pic->property("sourceSize").toSize();
        QVERIFY(decodeSize.width() > 0 && decodeSize.height() > 0);

        // Large monitors scale faces and cells smoothly while keeping face sourceSize constant.
        for (const QSize sz : {QSize(2080, 1386), QSize(2560, 1440)}) {
            ui.window->resize(sz);
            QTRY_COMPARE(ui.root->size().toSize(), sz);
            settle(ui.window);
            const int facePx = view->property("faceSize").toInt();
            QVERIFY2(facePx > 135 && facePx <= 152, qPrintable(QString::number(facePx)));
            QVERIFY2(grid->property("cellHeight").toInt() > 210, qPrintable(QString::number(grid->property("cellHeight").toInt())));
            QTRY_VERIFY((pic = facePic()) != nullptr);
            QCOMPARE(pic->property("sourceSize").toSize(), decodeSize);
        }

        // Narrow minimum window keeps peopleNote and command/action controls inside peopleView and above peopleGrid.
        ui.window->resize(720, 480);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        settle(ui.window);
        auto *note = named(view, "peopleNote");
        auto *copy = named(view, "peopleCopy");
        QVERIFY(note && copy);
        QTRY_VERIFY(note->isVisible() && copy->isVisible());
        const QRectF viewRect = sceneRect(view).adjusted(-0.5, -0.5, 0.5, 0.5);
        const QRectF gridRect = sceneRect(grid);
        for (QQuickItem *item : {note, copy, named(view, "peopleIndexButton")}) {
            if (!item || !item->isVisible())
                continue;
            const QRectF r = sceneRect(item);
            QVERIFY2(viewRect.contains(r),
                     qPrintable(QStringLiteral("%1 %2,%3 %4x%5 outside view %6,%7 %8x%9")
                                    .arg(item->objectName())
                                    .arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height())
                                    .arg(viewRect.x()).arg(viewRect.y()).arg(viewRect.width()).arg(viewRect.height())));
            QVERIFY2(r.bottom() <= gridRect.top() + 0.5,
                     qPrintable(QStringLiteral("%1 overlaps peopleGrid").arg(item->objectName())));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS_IN_PARTS(SearchUiTests, 4)

#include "ui_tests_search.moc"
