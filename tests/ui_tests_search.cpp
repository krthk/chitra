// Click-through UI tests: search. Run with `chitra_ui_tests SearchUiTests [testFunction...]`.
#include "albumpicker.h"
#include "ui_test_support.h"
#include "autoindex.h"
#include "indexjob.h"
#include "infopanel.h"
#include "peoplecontroller.h"
#include "searchcontroller.h"

class SearchUiTests : public UiTestBase {
    Q_OBJECT

private slots:
    // #573: what a search found goes into an album as any selection does.
    void searchResultsGoIntoAnAlbum() {
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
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
        QVERIFY(named(ui.root, "searchIcon")->property("running").toBool());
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
        auto *chip = named(ui.root, "searchChip0");
        QCOMPARE(QAccessible::queryAccessibleInterface(chip)->text(QAccessible::Name), QString("Date: March 2019"));

        // Text in photos as well.
        worker.find({"2019-03-1", "2019-04-1"});
        pressChar(ui.window, '/');
        typeText(ui.window, "\"exit\"");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 1, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 2, kWorkerMs);
        ui.snapshot("chips");

        // By mouse: the date goes, and what is left is searched for.
        click(ui.window, named(ui.root, "searchChipRemove0"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 2, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 1, kWorkerMs);

        // Backspace: back to its words, to edit; then to nothing, which ends the search.
        pressChar(ui.window, '/');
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
        settle(ui.window);
        auto *count = named(ui.root, "photoCountLabel");
        QVERIFY(count->isVisible());
        const QRectF field = sceneRect(named(ui.root, "searchBox")), counted = sceneRect(count);
        QCOMPARE(photos(), before);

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
                QCOMPARE(photos(), before);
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
            pressKey(ui.window, Qt::Key_Escape);
            pressChar(ui.window, '/');
            typeText(ui.window, typed);
            QTRY_COMPARE_WITH_TIMEOUT(readingShown(ui), line, kWorkerMs);
        };
        const auto focused = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->hasActiveFocus();
        };

        // Down: the last part that has other readings, round to the first again.
        start("rose japan", "Person: Rose Carter | Place: Japan");
        pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | Album: Japan"));
        pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | photos of “japan”"));
        pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(readingShown(ui), QString("Person: Rose Carter | Place: Japan"));
        QVERIFY(focused("searchInput"));

        // Enter runs the reading on the line.
        start("japan", "Place: Japan");
        pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(readingShown(ui), QString("Album: Japan"));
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

        // Tab: from the field to the parts in order, past the one without a choice, then the clear button.
        start("rose garden japan", "Person: Rose Carter | photos of “garden” | Place: Japan");
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(focused("searchReadingPiece0"));
        QVERIFY(!named(ui.root, "granularitySwitcher")->isVisible()); // still in the search
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(focused("searchReadingPiece2"));
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(focused("searchClearButton"));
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
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(focused("searchInput"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().value(worker.asked().size() - 1), QString("describe rose garden japan"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);

        // The line follows the catalog, and the keyboard stays on the part it was on.
        start("rose garden japan", "Person: Rose Carter | photos of “garden” | Place: Japan");
        pressKey(ui.window, Qt::Key_Tab);
        pressKey(ui.window, Qt::Key_Tab);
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
        pressKey(ui.window, Qt::Key_Backspace);
        QCOMPARE(readingShown(ui), QString("photos of “japan”"));
        pressKey(ui.window, Qt::Key_Down);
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
        pressKey(ui.window, Qt::Key_Tab);
        settle(ui.window);
        const QRectF line = sceneRect(named(ui.root, "searchReading")), first = sceneRect(readingPieces(ui).first());
        QVERIFY(readingPieces(ui).first()->hasActiveFocus());
        QVERIFY(first.left() >= line.left() - 0.5 && first.right() <= line.right() + 0.5);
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
        QVERIFY(input->hasActiveFocus());
        if (to == "show") {
            ui.backend->openViewerForKeys({"icloud|2026-12-3"});
            QTRY_VERIFY_WITH_TIMEOUT(!input->hasActiveFocus(), kWorkerMs);
            QVERIFY(ui.backend->viewerOpen());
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
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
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
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        auto *grid = named(ui.root, "gridList");
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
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
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 648, kWorkerMs);
        settle(ui.window);
        QCOMPARE(ui.backend->focusedIndex(), focused);
        QCOMPARE(place(), before);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void searchSaysWhyThereAreNoPhotos_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("heading");
        QTest::addColumn<bool>("command");
        QTest::newRow("no index") << "index_missing" << "Search isn\u2019t set up yet" << true;
        QTest::newRow("faces not looked for") << "faces_missing" << "Your photos haven\u2019t been checked for faces yet" << true;
        QTest::newRow("nothing found") << "" << "No photos match" << false;
        QTest::newRow("failed") << "internal" << "The search didn\u2019t work" << false;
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
        // The field keeps the keyboard, to change the search or leave it.
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #478: opened from People, a person without photos leads back there, and there is nothing to reword.
    void aPersonWithoutPhotosSaysWhereEscapeGoes_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("heading");
        QTest::addColumn<QString>("explanation");
        QTest::newRow("none found") << "" << "No photos match" << "Chitra didn\u2019t recognize John Adams in any photo it has looked at.";
        QTest::newRow("no picture") << "no_face_crops" << "Can\u2019t recognize John Adams yet"
                                    << "Chitra goes by the pictures of a face that iCloud keeps, and has none here. They arrive as your library syncs.";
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
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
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
                 QString("It downloads no photos this time, because iCloud is offline or signed out."));
        QVERIFY(named(sheet, "indexSheetWhat"));
        QVERIFY(!named(sheet, "indexSheetFetch") && !named(sheet, "indexSheetLeft"));
        QVERIFY(!named(sheet, "indexSheetGpu")); // what the graphics card needs is here
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, "indexStartButton")->hasActiveFocus(), kWorkerMs);
        settle(ui.window);
        ui.snapshot("sheet");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->noticeMessage(),
                                  QString("Chitra looked at the photos on this computer, but iCloud is offline or signed out."), kWorkerMs);
        QCOMPARE(ui.backend->errorMessage(), QString());
        QVERIFY(worker.asked().contains("index --json"));
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // How many photos seedPeopleCatalog's people are in: John Adams in most, the Qs in ever fewer.
    static QMap<QString, int> peopleCounts() {
        QMap<QString, int> counts{{"p-adams", 640}, {"p-jefferson", 600}, {"p-washington", 1}, {"p-lost", -1}};
        for (int i = 1; i <= 16; ++i)
            counts.insert(QStringLiteral("q%1").arg(i, 2, 10, QLatin1Char('0')), 500 - i);
        return counts;
    }

    // Whether the round picture on screen is this fixture's face, by its colours at some points.
    static bool showsFace(UiHarness &ui, const QString &person, const QString &fixture) {
        auto *cell = named(ui.root, qPrintable("person_" + person));
        auto *face = cell ? named(cell, "face") : nullptr;
        const QImage frame = grabScene(ui.window), crop(CHITRA_SOURCE_DIR "/fixtures/portraits/crop-" + fixture + ".jpg");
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
        QVERIFY(named(ui.root, "searchIcon")->property("running").toBool());
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(ui.visibleTile("icloud|2026-12-0"));
        QVERIFY(!loader->property("active").toBool());
        const auto searchBox = [&] {
            auto *box = named(ui.root, "searchBox");
            return box->mapRectToScene(QRectF(0, 0, box->width(), box->height()));
        };
        const QRectF boxBefore = searchBox();
        pressKey(ui.window, Qt::Key_Escape); // not now
        QVERIFY(!named(ui.root, "searchIcon")->property("running").toBool());
        row->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return); // by keyboard, too
        QVERIFY(named(ui.root, "searchIcon")->property("running").toBool());
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
        auto *grid = named(ui.root, "peopleGrid");
        QVERIFY(grid && grid->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(grid->hasActiveFocus(), kWorkerMs);
        settle(ui.window);
        QVERIFY(!named(ui.root, "searchIcon")->property("running").toBool());
        QCOMPARE(searchBox().topRight(), boxBefore.topRight());
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("People"));
        QVERIFY(!named(ui.root, "photoCountLabel")->isVisible());
        QVERIFY(!named(ui.root, "emptyState")->isVisible());
        QVERIFY(!named(ui.root, "scrubberRail")->isVisible());
        QCOMPARE(named(ui.root, "peopleNote")->property("text").toString(), QString("Faces checked in 600 of 648 photos so far"));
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
        QVERIFY(named(ui.root, "searchIcon")->property("running").toBool());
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
        QVERIFY(note->property("text").toString().startsWith("Found by likeness"));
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
        pressKey(ui.window, Qt::Key_Escape);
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
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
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
        QCOMPARE(note->property("text").toString(), QString("Your photos haven\u2019t been checked for faces yet"));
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
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "byFaceNote")->property("text").toString().startsWith("Chitra isn\u2019t sure"), kWorkerMs);
        // Forward and back with the view unloaded in between.
        ui.backend->setView("all");
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 648, kWorkerMs);
        QVERIFY(!named(ui.root, "byFaceNote")->isVisible());
        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 1, kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleGrid") && named(ui.root, "peopleGrid")->hasActiveFocus(), kWorkerMs);
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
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
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The field fits beside the bar's other controls at any width and in either direction.
    // #467: search is set up from the search that needed it, by keyboard: the sheet says what is
    // downloaded, only Start starts it, the cloud shows how far it is, and then the search answers.
    void searchIsSetUpFromTheWindow_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QSize>("window");
        QTest::newRow("en") << "en" << QSize(1100, 700);
        QTest::newRow("de, small") << "de" << QSize(720, 480);
        QTest::newRow("ar") << "ar" << QSize(1100, 700);
    }

    void searchIsSetUpFromTheWindow() {
        QFETCH(QString, language);
        QFETCH(QSize, window);
        const bool english = language == "en";
        UiHarness ui;
        QVERIFY(ui.init("index-setup-" + language, language, false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->resize(window);
        QTRY_COMPARE(ui.root->size().toSize(), window);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.removeIndex();
        worker.status({{"index", "missing"}, {"missing_bytes", QJsonObject{{"model", 755'000'000}, {"face_model", 39'000'000}}}, {"provider", "cuda"}});
        worker.build({QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 300}, {"total", 648}, {"rate", 2.0}}});
        worker.holdBuild(true);
        worker.find({"2019-03-2"});
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QQuickItem *button = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((button = named(ui.root, "searchStateIndexButton")) && button->isVisible(), kWorkerMs);
        QVERIFY(named(ui.root, "searchStateCopy")->isVisible()); // the command stays
        QCOMPARE(worker.asked(), QStringList());
        auto *dialog = ui.window->findChild<QObject *>("indexDialog");
        QVERIFY(dialog);
        QVERIFY(!ui.window->findChild<QObject *>("indexSheet")); // not loaded until it's used
        const auto tabTo = [&](QQuickItem *item) {
            for (int i = 0; i < 40 && !item->hasActiveFocus(); ++i)
                pressKey(ui.window, Qt::Key_Tab);
            return item->hasActiveFocus();
        };
        QVERIFY(tabTo(button));
        const auto sheetText = [&](const char *name) {
            auto *item = dialog->property("contentItem").value<QQuickItem *>();
            auto *label = item ? named(item, qPrintable(QStringLiteral("indexSheet%1").arg(name))) : nullptr;
            return label && label->isVisible() ? label->property("text").toString() : QString();
        };

        // Not now.
        worker.hold(true);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("opened").toBool(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        QVERIFY(!sheetText("Checking").isEmpty());
        auto *start = named(dialog->property("contentItem").value<QQuickItem *>(), "indexStartButton");
        QVERIFY(start->isVisible() && !start->isEnabled());
        QVERIFY(!start->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return); // too early: it doesn't say yet what it would do
        QVERIFY(dialog->property("opened").toBool());
        QVERIFY(!ui.backend->isIndexRunning());
        worker.hold(false);
        QTRY_VERIFY_WITH_TIMEOUT(!sheetText("Download").isEmpty(), kWorkerMs);
        if (english) {
            QCOMPARE(sheetText("Download"), QString("First it downloads what it needs for that, about 794 MB."));
            QCOMPARE(sheetText("Gpu"), QString("It uses your NVIDIA graphics card. What that needs is downloaded if it isn’t here yet, up to 2.4 GB."));
            QCOMPARE(sheetText("Private"), QString("This happens on this computer, and nothing leaves it."));
        }
        settle(ui.window);
        ui.snapshot("sheet");
        auto *sheet = dialog->property("contentItem").value<QQuickItem *>();
        for (const char *name : {"indexStartButton", "indexCancelButton"}) {
            auto *item = named(sheet, name);
            const QRectF at = item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
            QVERIFY(item->isVisible() && QRectF(QPointF(), ui.root->size()).contains(at));
        }
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), kWorkerMs);
        QCOMPARE(worker.asked().size(), 1);
        QVERIFY(!ui.backend->isIndexRunning());

        // Now.
        QVERIFY(tabTo(button));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!sheetText("Download").isEmpty(), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, "indexStartButton")->hasActiveFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), kWorkerMs);
        QVERIFY(ui.backend->isIndexRunning());
        auto *state = named(ui.root, "searchStateIndexStatus");
        if (english)
            QTRY_COMPARE_WITH_TIMEOUT(state->property("text").toString(), QString("Getting search ready: 300 of 648"), kWorkerMs);
        else
            QTRY_VERIFY_WITH_TIMEOUT(state->property("text").toString().contains("648") || state->property("text").toString().contains(QStringLiteral("٦٤٨")), kWorkerMs);
        QCOMPARE(worker.asked().last(), QString("index --json"));
        QVERIFY(!named(ui.root, "searchStateCopy")->isVisible()); // it would only say that this one runs
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, named(ui.root, "syncStatusButton"));
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        QCOMPARE(popup->findChild<QQuickItem *>("indexStatusLabel")->property("text"), state->property("text")); // below "Can’t reach iCloud"
        QVERIFY(popup->findChild<QQuickItem *>("indexStopAction")->isVisible());
        if (english)
            QCOMPARE(popup->findChild<QQuickItem *>("indexTimeLabel")->property("text").toString(), QString("About 3 minutes left in this step"));
        settle(ui.window);
        ui.snapshot("progress");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);

        // The search that waited for it.
        QCOMPARE(ui.backend->totalCount(), 0);
        worker.makeIndex();
        worker.holdBuild(false);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-2"), kWorkerMs);
        QCOMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(popup->findChild<QQuickItem *>("indexStatusLabel")->property("text").toString(), QString()); // it is over
        if (english)
            QCOMPARE(ui.backend->noticeMessage(), QString("Search is ready"));
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #481: nobody asks for search, and it gets ready. The first time a notice says so, once; Search,
    // People and the cloud's menu say how far it is, and why when it isn't going on.
    void searchGetsReadyByItself_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QSize>("window");
        QTest::newRow("en") << "en" << QSize(1100, 700);
        QTest::newRow("de, small") << "de" << QSize(720, 480);
        QTest::newRow("ar") << "ar" << QSize(1100, 700);
    }

    void searchGetsReadyByItself() {
        QFETCH(QString, language);
        QFETCH(QSize, window);
        const bool english = language == "en";
        std::unique_ptr<SearchWorker> worker;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-" + language, language, false, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->removeIndex();
            worker->status({{"index", "missing"}, {"missing_bytes", QJsonObject{{"model", 1'100'000'000}, {"face_model", 39'000'000}}}, {"provider", "cpu"},
                            {"faces", QJsonObject{{"waiting", 12'000}, {"needs_larger", 12'000}}}});
            worker->build({QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 300}, {"total", 648}, {"rate", 2.0}}});
            worker->holdBuild(true);
            worker->find({"2019-03-2"});
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }));
        ui.window->resize(window);
        QTRY_COMPARE(ui.root->size().toSize(), window);
        const auto textOf = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };

        QTRY_VERIFY_WITH_TIMEOUT(!textOf("indexNoticeText").isEmpty(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(worker->asked().filter("index --json").size(), 1, kWorkerMs);
        settle(ui.window);
        QVERIFY(ui.visibleTile("icloud|2026-12-0")); // the photos stay in view, and the keyboard stays theirs
        for (const char *name : {"indexNoticeText", "indexNoticeStop", "indexNoticePreferences", "indexNoticeDismiss"}) {
            auto *item = named(ui.root, name);
            if (!item->isVisible() && window.width() < 800 && QByteArray(name) == "indexNoticePreferences")
                continue; // gives way first
            QVERIFY2(item->isVisible() && !item->hasActiveFocus()
                         && ui.root->boundingRect().contains(item->mapRectToItem(ui.root, item->boundingRect())), name);
        }
        if (english) {
            QCOMPARE(textOf("indexNoticeText"),
                     QString("Getting search ready on this computer. Downloads up to 1.1 GB to start."));
        }
        ui.snapshot("notice");
        const auto focusOn = [&](const char *name) {
            for (int i = 0; i < 40 && !named(ui.root, name)->hasActiveFocus(); ++i)
                pressKey(ui.window, Qt::Key_Tab);
            return named(ui.root, name)->hasActiveFocus();
        };
        // Its settings, and then it goes away for good. A narrow window has no room for the button.
        if (!named(ui.root, "indexNoticePreferences")->isVisible()) {
            ui.window->resize(1600, window.height());
            QTRY_VERIFY(named(ui.root, "indexNoticePreferences")->isVisible());
        }
        QVERIFY(focusOn("indexNoticePreferences"));
        pressKey(ui.window, Qt::Key_Return);
        auto *preferences = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY_WITH_TIMEOUT(preferences->property("opened").toBool(), kWorkerMs);
        QVERIFY(named(preferences->property("contentItem").value<QQuickItem *>(), "setting_search.index"));
        settle(ui.window);
        auto *content = preferences->property("contentItem").value<QQuickItem *>();
        QTRY_VERIFY(inViewport(named(content, "setting_search.index"), named(content, "preferencesSettings")));
        ui.snapshot("search-preferences");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!preferences->property("visible").toBool(), kWorkerMs);
        QVERIFY(focusOn("indexNoticeDismiss"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(textOf("indexNoticeText").isEmpty(), kWorkerMs);
        QVERIFY(ui.backend->isIndexRunning());

        // A search has to wait, and says how far it is. The keyboard is where it belongs.
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!textOf("searchStateIndexStatus").isEmpty(), kWorkerMs);
        if (english) {
            QCOMPARE(textOf("searchStateTitle"), QString("Search is being prepared"));
            QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateIndexStatus"), QString("Getting search ready: 300 of 648"), kWorkerMs);
        }
        QVERIFY(textOf("searchStateCopy").isEmpty()); // nothing to do for the user
        if (english)
            QCOMPARE(textOf("searchStateIndexButton"), QString("Stop"));
        settle(ui.window);
        ui.snapshot("preparing");

        // Stop, in the menu, holds. The menu, Search and People offer to go on.
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        auto *menu = popup->property("contentItem").value<QQuickItem *>();
        const auto openMenu = [&] {
            auto *cloud = named(ui.root, "syncStatusButton"), *header = named(ui.root, "syncHeader");
            if (!header->boundingRect().contains(cloud->mapRectToItem(header, cloud->boundingRect())))
                return false; // pushed out by the button before it
            click(ui.window, cloud);
            return QTest::qWaitFor([&] { return popup->property("opened").toBool(); }, kWorkerMs);
        };
        QVERIFY(openMenu());
        QVERIFY(!named(menu, "indexResumeAction")->isVisible());
        click(ui.window, named(menu, "indexStopAction"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->autoIndex()->property("state").toString(), QString("stopped"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);
        const QString held = "Getting search ready was stopped. It goes on the next time you start Chitra.";
        if (english) {
            QCOMPARE(textOf("searchStateTitle"), QString("Search isn’t ready yet"));
            QCOMPARE(textOf("searchStateText"), held);
            QCOMPARE(textOf("searchStateIndexButton"), QString("Continue"));
            // #535: with search.index = local, the next start downloads nothing: nothing is promised.
            const QString local = "Getting search ready was stopped.";
            ui.backend->setSetting("search.index", "local");
            QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateText"), local, kWorkerMs);
            QVERIFY(openMenu());
            QCOMPARE(named(menu, "indexHeldLabel")->property("text").toString(), local);
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);
            ui.backend->setSetting("search.index", "auto");
            QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateText"), held, kWorkerMs);
        }
        QVERIFY(openMenu());
        if (english)
            QCOMPARE(named(menu, "indexHeldLabel")->property("text").toString(), held);
        QVERIFY(named(menu, "indexResumeAction")->isVisible() && !named(menu, "indexStopAction")->isVisible());
        settle(ui.window);
        ui.snapshot("stopped");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);

        // It goes on, and the search that waited is answered.
        QVERIFY(focusOn("searchStateIndexButton"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->isIndexRunning(), kWorkerMs);
        QVERIFY(textOf("indexNoticeText").isEmpty()); // said once
        worker->makeIndex();
        worker->status({{"index", "ok"}, {"provider", "cpu"}});
        worker->holdBuild(false);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-2"), kWorkerMs);
        QCOMPARE(ui.backend->totalCount(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->autoIndex()->property("state").toString(), QString("idle"), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The notice says how much is downloaded: in all once that is known.
    void searchNoticeAddsUpTheDownloads_data() {
        QTest::addColumn<QJsonArray>("statuses");
        QTest::addColumn<QString>("says");
        const QJsonObject missing{{"index", "missing"}, {"provider", "cpu"}}, ready{{"index", "ok"}, {"provider", "cpu"}, {"pending", 0},
            {"faces", QJsonObject{{"waiting", 12'000}, {"needs_larger", 12'000}}}, {"text", QJsonObject{{"waiting", 400}, {"needs_larger", 400}}}};
        QTest::newRow("known") << QJsonArray{missing, ready} << "Getting search ready on this computer. Downloads about 2.4 GB, once.";
        QTest::newRow("known at once") << QJsonArray{ready} << "Getting search ready on this computer. Downloads about 2.4 GB, once.";
        QTest::newRow("not yet") << QJsonArray{missing} << "Getting search ready on this computer.";
    }
    void searchNoticeAddsUpTheDownloads() {
        QFETCH(QJsonArray, statuses);
        QFETCH(QString, says);
        std::unique_ptr<SearchWorker> worker;
        QTemporaryDir sidecar;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-notice", "en", true, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->removeIndex();
            worker->statuses(statuses);
            worker->build({});
            worker->holdBuild(true);
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }, recordingSidecar(sidecar.path()), true));
        if (statuses.size() > 1) { // the first run is over, and the notice still there
            QTRY_COMPARE_WITH_TIMEOUT(worker->asked().filter("index --json").size(), 1, kWorkerMs);
            worker->holdBuild(false);
        }
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "indexNoticeText") && named(ui.root, "indexNoticeText")->isVisible(), kWorkerMs);
        QTRY_VERIFY2_WITH_TIMEOUT(named(ui.root, "indexNoticeText") && named(ui.root, "indexNoticeText")->property("text").toString() == says,
                                  qPrintable(ui.backend->autoIndex()->property("state").toString()), kWorkerMs);
        // One line at the default window size, or two in a longer language.
        ui.window->resize(1100, 700);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(1100, 700));
        const QStringList catalogs = QDir(":/i18n").entryList({"*.json"});
        QVERIFY(catalogs.size() > 10);
        for (const QString &catalog : catalogs) {
            if (statuses.size() > 1)
                break; // the notice goes with the last run
            const QString language = QFileInfo(catalog).completeBaseName();
            QVERIFY(writeFile(ui.dir.filePath("language"), language.toUtf8()));
            QTRY_COMPARE_WITH_TIMEOUT(ui.translator->language(), language, kWorkerMs);
            settle(ui.window);
            const int lines = named(ui.root, "indexNoticeText")->property("lineCount").toInt();
            QVERIFY2(lines == 1 || (lines == 2 && language != "en"), qPrintable(QString("%1: %2 lines").arg(language).arg(lines)));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The notice is one row at the default window size, Info panel or not (#531). Narrower, or in a
    // longer language, Preferences… goes before the text wraps.
    void searchNoticeStaysOnOneRow() {
        std::unique_ptr<SearchWorker> worker;
        QTemporaryDir sidecar;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-row", "en", true, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->removeIndex();
            worker->status({{"index", "missing"}, {"missing_bytes", QJsonObject{{"model", 1'100'000'000}}}, {"provider", "cpu"}});
            worker->build({});
            worker->holdBuild(true);
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }, recordingSidecar(sidecar.path()), true));
        const auto item = [&](const char *name) { return named(ui.root, name); };
        const auto shown = [&](const char *name) { return item(name) && item(name)->isVisible(); };
        const auto resize = [&](int width) {
            ui.window->resize(width, 800);
            QTRY_COMPARE(ui.root->size().toSize(), QSize(width, 800));
            settle(ui.window);
        };
        const auto rect = [&](const char *name) { return item(name)->mapRectToItem(ui.root, item(name)->boundingRect()); };
        const auto lines = [&] { return item("indexNoticeText")->property("lineCount").toInt(); };
        const auto oneRow = [&] { return item("indexNotice")->height() == item("indexNoticeStop")->height() + 16; };
        const auto stacked = [&] { return rect("indexNoticeStop").top() >= rect("indexNoticeText").bottom(); };
        // Nothing of the notice overlaps, leaves it or is cut off.
        const auto intact = [&] {
            const QRectF notice = rect("indexNotice");
            QList<QRectF> parts;
            for (const char *name : {"indexNoticeText", "indexNoticeStop", "indexNoticePreferences", "indexNoticeDismiss"}) {
                if (!shown(name))
                    continue;
                const QRectF part = rect(name);
                if (!notice.contains(part) || std::any_of(parts.cbegin(), parts.cend(), [&](const QRectF &other) { return other.intersects(part); }))
                    return false;
                parts.append(part);
            }
            auto *text = item("indexNoticeText");
            return text->property("contentWidth").toReal() <= text->width() && text->property("contentHeight").toReal() <= text->height();
        };

        // Preferences… goes only when the whole row, with its margins and gaps, has no room.
        const auto goneTooSoon = [&] {
            const auto wide = [&](const char *name) { return std::ceil(item(name)->implicitWidth()); };
            return !shown("indexNoticePreferences") && !stacked()
                && wide("indexNoticeText") + 12 + wide("indexNoticeStop") + 8 + wide("indexNoticePreferences") + 8
                           + wide("indexNoticeDismiss") + 32
                       <= item("indexNotice")->width();
        };

        QTRY_VERIFY_WITH_TIMEOUT(shown("indexNoticeText"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(item("indexNoticeText")->property("text").toString(),
                                  QString("Getting search ready on this computer. Downloads up to 1.1 GB to start."), kWorkerMs);
        for (const bool info : {false, true}) {
            if (info) {
                click(ui.window, ui.visibleTile("icloud|2026-12-0"));
                QTest::keyClick(ui.window, Qt::Key_I);
                QTRY_VERIFY(shown("infoPanel"));
            }
            resize(1280);
            qInfo() << "1280, info" << info << "notice" << item("indexNotice")->width() << "preferences" << shown("indexNoticePreferences");
            QVERIFY2(oneRow() && lines() == 1, info ? "info open" : "info closed");
            QVERIFY(shown("indexNoticeStop") && shown("indexNoticeDismiss") && intact() && !goneTooSoon());
            QCOMPARE(item("indexNoticeDismiss")->width(), item("indexNoticeDismiss")->height());
            QCOMPARE(item("indexNoticeDismiss")->height(), item("indexNoticeStop")->height());
        }
        ui.snapshot("notice-info");
        resize(1100);
        qInfo() << "1100 notice" << item("indexNotice")->width() << "preferences" << shown("indexNoticePreferences");
        QVERIFY(oneRow() && lines() == 1 && intact() && !goneTooSoon());

        // Every language: the text only wraps once Preferences… is gone or there is a row of buttons below.
        const QStringList catalogs = QDir(":/i18n").entryList({"*.json"});
        QVERIFY(catalogs.size() > 10);
        for (const QString &catalog : catalogs) {
            const QString language = QFileInfo(catalog).completeBaseName();
            QVERIFY(writeFile(ui.dir.filePath("language"), language.toUtf8()));
            QTRY_COMPARE_WITH_TIMEOUT(ui.translator->language(), language, kWorkerMs);
            for (const int width : {1280, 1100, 900}) {
                resize(width);
                const QString where = QString("%1 at %2").arg(language).arg(width);
                QVERIFY2(intact() && shown("indexNoticeStop") && shown("indexNoticeDismiss"), qPrintable(where));
                QVERIFY2(!shown("indexNoticePreferences") || lines() == 1 || stacked(), qPrintable(where));
                QVERIFY2(!goneTooSoon(), qPrintable(where));
            }
        }
        QVERIFY(writeFile(ui.dir.filePath("language"), "en"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.translator->language(), QString("en"), kWorkerMs);

        // A Preferences… button that goes hands the keyboard to Stop.
        resize(1600);
        QVERIFY(shown("indexNoticePreferences"));
        for (int i = 0; i < 40 && !item("indexNoticePreferences")->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(item("indexNoticePreferences")->hasActiveFocus());
        for (int width = 1550; width >= 900 && shown("indexNoticePreferences"); width -= 50)
            resize(width);
        QVERIFY(!shown("indexNoticePreferences"));
        QTRY_VERIFY(item("indexNoticeStop")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(item("indexNoticeDismiss")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Backtab);
        QVERIFY(item("indexNoticeStop")->hasActiveFocus());

        // Narrow: both still take the pointer.
        resize(900);
        QVERIFY(intact());
        for (const char *name : {"indexNoticeStop", "indexNoticeDismiss"}) {
            // Held, and let go elsewhere: the pointer reaches it, and nothing happens yet.
            QTest::mousePress(ui.window, Qt::LeftButton, {}, rect(name).center().toPoint());
            QVERIFY2(item(name)->property("down").toBool(), name);
            QTest::mouseRelease(ui.window, Qt::LeftButton, {}, rect("indexNoticeText").center().toPoint());
        }
        click(ui.window, item("indexNoticeDismiss"));
        QTRY_VERIFY(!shown("indexNoticeText"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Most of a library can wait for iCloud: People, a search that finds nothing and the cloud's menu say
    // so, and promise nothing. The cloud also says it to a pointer that rests on it.
    void whatWaitsForICloudIsSaid() {
        std::unique_ptr<SearchWorker> worker;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-icloud", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->status({{"index", "ok"}, {"provider", "cpu"}, {"faces", QJsonObject{{"waiting", 48}, {"needs_larger", 48}}}});
            worker->find({});
            if (!seedPeopleCatalog(dataDir, rootDir))
                return false;
            worker->people(peopleCounts(), 600);
            return execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->autoIndex()->property("waitingFor").toString(), QString("offline"), kWorkerMs);
        const QString menuSays = "Search: the rest of your photos waits until iCloud can be reached.";
        auto *cloud = named(ui.root, "syncStatusButton");
        settle(ui.window);
        QTest::mouseMove(ui.window, cloud->mapToScene(QPointF(cloud->width() / 2, cloud->height() / 2)).toPoint());
        const auto tooltip = [&]() -> QObject * {
            QObject *tip = QQmlProperty(cloud, "ToolTip.toolTip", qmlContext(cloud)).read().value<QObject *>();
            return tip && tip->property("visible").toBool() ? tip : nullptr;
        };
        QTRY_VERIFY_WITH_TIMEOUT(tooltip(), kWorkerMs);
        QVERIFY2(tooltip()->property("text").toString().contains(menuSays), qPrintable(tooltip()->property("text").toString()));

        click(ui.window, cloud);
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        auto *menu = popup->property("contentItem").value<QQuickItem *>();
        QVERIFY(named(menu, "indexHeldLabel")->isVisible());
        QCOMPARE(named(menu, "indexHeldLabel")->property("text").toString(), menuSays);
        QVERIFY(!named(menu, "indexResumeAction")->isVisible()); // it couldn't do anything
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);

        // #535: a click before the tooltip is due: it must not come up over the menu afterwards.
        QTest::mouseMove(ui.window, QPoint(ui.window->width() / 2, ui.window->height() / 2));
        QTRY_VERIFY_WITH_TIMEOUT(!tooltip() && !cloud->property("hovered").toBool(), kWorkerMs);
        QTest::mouseMove(ui.window, cloud->mapToScene(QPointF(cloud->width() / 2, cloud->height() / 2)).toPoint());
        click(ui.window, cloud);
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        QTest::qWait(1000); // past ToolTip.delay
        QVERIFY(cloud->property("hovered").toBool());
        QVERIFY(!tooltip());
        ui.snapshot("cloud-menu");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);

        const QString rest = "The rest of your photos waits until iCloud can be reached.";
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleNote") && named(ui.root, "peopleNote")->isVisible(), kWorkerMs);
        QCOMPARE(named(ui.root, "peopleNote")->property("text").toString(), "Faces checked in 600 of 648 photos. " + rest);
        settle(ui.window);
        ui.snapshot("people");

        pressChar(ui.window, '/');
        typeText(ui.window, "\"invoice\"");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchStateTitle") && named(ui.root, "searchStateTitle")->isVisible(), kWorkerMs);
        QCOMPARE(named(ui.root, "searchStateTitle")->property("text").toString(), QString("No photos match"));
        QCOMPARE(named(ui.root, "searchStateText")->property("text").toString(), "Try other words, or remove a part of the search.\n" + rest);
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #481: what needs the user is said, with what to do, in Search and People.
    void searchSaysWhatItWaitsFor_data() {
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<QByteArray>("sql");
        QTest::addColumn<QString>("detail");
        QTest::addColumn<QString>("button");
        const QByteArray image = "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');";
        QTest::newRow("no photo is here") << QByteArray("auto") << QByteArray("DELETE FROM cache_entries;")
            << "No photos are on this computer yet. Chitra looks at them as they arrive." << "";
        QTest::newRow("offline") << QByteArray("auto") << image
            << "The rest of your photos waits until iCloud can be reached." << "";
        QTest::newRow("not allowed") << QByteArray("local") << image
            << "This needs photos that aren’t on this computer, and Chitra is set not to download them by itself." << "Look at more photos…";
    }

    void searchSaysWhatItWaitsFor() {
        QFETCH(QByteArray, mode);
        QFETCH(QByteArray, sql);
        QFETCH(QString, detail);
        QFETCH(QString, button);
        std::unique_ptr<SearchWorker> worker;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-waits", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->status({{"index", "ok"}, {"provider", "cpu"}, {"text", QJsonObject{{"waiting", 30}, {"needs_larger", 30}}}});
            worker->fail("ocr_missing", 70);
            return seedPeopleCatalog(dataDir, rootDir) && execCatalog(dataDir, sql);
        }));
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->autoIndex()->property("state").toString() == "idle", kWorkerMs);
        ui.backend->setSetting("search.index", QString::fromUtf8(mode));
        pressChar(ui.window, '/');
        typeText(ui.window, "\"invoice\"");
        pressKey(ui.window, Qt::Key_Return);
        const auto textOf = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };
        QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateText"), detail, kWorkerMs);
        QCOMPARE(textOf("searchStateTitle"), QString("Search isn’t ready yet"));
        QCOMPARE(textOf("searchStateIndexButton"), button);
        if (!button.isEmpty()) {
            click(ui.window, named(ui.root, "searchStateIndexButton"));
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->indexJob()->plan().value("ready").toBool(), true, kWorkerMs);
        }
        ui.warnings.removeIf([](const QString &line) { return line.contains("Photo not cached while offline."); });
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void searchSaysWhyItIsNotReady_data() {
        QTest::addColumn<bool>("battery");
        QTest::addColumn<QString>("problem");
        QTest::addColumn<QString>("title");
        QTest::addColumn<QString>("detail");
        QTest::addColumn<QString>("button");
        QTest::newRow("on battery") << true << "" << "Search isn’t ready yet" << "Getting search ready waits until this computer is plugged in. It goes on the next time Chitra starts or syncs then." << "Continue";
        QTest::newRow("no network") << false << "download_failed" << "Search isn’t ready yet"
                                    << "Couldn’t download what search needs. Check your connection and try again." << "Try again";
    }

    void searchSaysWhyItIsNotReady() {
        QFETCH(bool, battery);
        QFETCH(QString, problem);
        QFETCH(QString, title);
        QFETCH(QString, detail);
        QFETCH(QString, button);
        std::unique_ptr<SearchWorker> worker;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-held", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->removeIndex();
            worker->status({{"index", "missing"}, {"provider", "cpu"}});
            worker->build({QJsonObject{{"error", QJsonObject{{"code", problem}, {"message", "as the test asked"}}}}}, 1);
            return seedPeopleCatalog(dataDir, rootDir) && QDir(rootDir).mkpath("power/BAT0")
                && writeFile(QDir(rootDir).filePath("power/BAT0/status"), battery ? "Discharging\n" : "Full\n")
                && execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }));
        const QString state = battery ? "battery" : "failed";
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->autoIndex()->property("state").toString(), state, kWorkerMs);
        QCOMPARE(ui.backend->errorMessage(), QString()); // not over the photos
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        const auto textOf = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };
        QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateTitle"), title, kWorkerMs);
        QCOMPARE(textOf("searchStateText"), detail);
        QCOMPARE(textOf("searchStateIndexButton"), button);
        QCOMPARE(worker->asked().filter("index --json").size(), battery ? 0 : 1);
        // The user can have it all the same.
        worker->holdBuild(true);
        click(ui.window, named(ui.root, "searchStateIndexButton"));
        QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateTitle"), QString("Search is being prepared"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(worker->asked().filter("index --json").size(), battery ? 1 : 2, kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #483: the cloud and its menu say everything that goes on: what matters most first, the rest below it.
    void cloudMenuSaysWhatGoesOn() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("cloud-activity", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->authState(), QString("authenticated"), kWorkerMs);
        auto *header = named(ui.root, "syncHeader");
        auto *icon = named(ui.root, "syncStateIcon");
        auto *button = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, button);
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        auto *menu = popup->property("contentItem").value<QQuickItem *>();
        // The state, whether the cloud turns, and the menu's lines from the top.
        const auto shown = [&] {
            QStringList out{header->property("coreState").toString(), icon->property("animate").toBool() ? "turns" : "still"};
            for (const char *name : {"syncStatusLabel", "syncTimeLabel", "uploadStatusLabel", "indexStatusLabel", "indexTimeLabel", "backgroundStatusLabel"}) {
                if (auto *label = named(menu, name); label->isVisible())
                    out << label->property("text").toString();
            }
            return out;
        };
        const auto goOn = [&](const QString &auth, const QString &phase, const QJsonObject &background, bool dies = false) {
            QJsonObject more{{"background", background}};
            if (dies)
                more.insert("dies", true);
            return syncStatusState(script.path(), auth, phase, false, 0, more);
        };
        const QJsonObject people{{"phase", "people"}, {"done", 0}, {"total", 0}}, none{{"phase", ""}, {"done", 0}, {"total", 0}};
        const auto details = [](int done) { return QJsonObject{{"phase", "details"}, {"done", done}, {"total", 60'000}}; };
        const QString index = "Getting search ready: 12,000 of 67,000", time = "About 46 minutes left in this step";
        using Lines = QStringList;
        QCOMPARE(shown(), (Lines{"connected", "still", "iCloud connected"}));

        // What the sidecar does after a sync. That isn't a sync: the next can start any time.
        QVERIFY(goOn("authenticated", "idle", people));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", "Syncing people…"}), kWorkerMs);
        QVERIFY(!ui.backend->syncBusy());
        QVERIFY(named(menu, "syncRefreshAction")->isEnabled());
        QVERIFY(goOn("authenticated", "idle", {{"phase", "media_types"}, {"done", 25}, {"total", 60'000}}));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", "Getting media types: 25 of 60,000"}), kWorkerMs);
        for (const int done : {3'000, 3'025}) {
            QVERIFY(goOn("authenticated", "idle", details(done)));
            ui.backend->refreshNow();
            QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", "Getting photo details: " + QLocale(QLocale::English).toString(done) + " of 60,000"}), kWorkerMs);
        }

        // Search being prepared comes before it, and a sync before both.
        SearchWorker worker(ui.dir.filePath("data"));
        worker.status({{"index", "missing"}, {"provider", "cpu"}});
        worker.build({QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 12'000}, {"total", 67'000}, {"rate", 20.0}}});
        worker.holdBuild(true);
        chitra::IndexJob *job = ui.backend->indexJob();
        job->check("");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(job->start());
        const QString photos = "Getting photo details: 3,025 of 60,000";
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", index, time, photos}), kWorkerMs);
        QVERIFY(named(menu, "indexStopAction")->isVisible());
        settle(ui.window);
        ui.snapshot("index");
        // The same to a screen reader and in the tooltip.
        QAccessibleInterface *spoken = QAccessible::queryAccessibleInterface(button);
        QCOMPARE(spoken->text(QAccessible::Name), QString("iCloud status: Working in the background"));
        QCOMPARE(spoken->text(QAccessible::Description), (Lines{index, time, photos, "Show account and sync details"}).join('\n'));
        // Files that wait don't take the headline, nor come between the index and its time.
        const auto upload = [&](const QString &state) {
            return syncStatusState(script.path(), "authenticated", "idle", false, 0, {{"background", details(3'025)},
                {"events", QJsonArray{QJsonObject{{"event", "upload_state"}, {"upload_id", 1}, {"state", state}}}}});
        };
        QVERIFY(upload("queued"));
        ui.backend->refreshNow();
        const QString waiting = "1 file waits until iCloud is connected"; // this sidecar offers no uploads
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", index, time, waiting, photos}), kWorkerMs);
        QCOMPARE(spoken->text(QAccessible::Description), (Lines{index, time, waiting, photos, "Show account and sync details"}).join('\n'));
        QVERIFY(upload("discarded"));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", index, time, photos}), kWorkerMs);
        QVERIFY(goOn("authenticated", "albums", details(3'025)));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"syncing", "turns", "Syncing albums…", index, time, photos}), kWorkerMs);
        settle(ui.window);
        ui.snapshot("sync");

        // Paused or without iCloud, that is what matters; search goes on by itself.
        QVERIFY(goOn("authenticated", "idle", none));
        ui.backend->toggleSyncPaused();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"paused", "still", "Library updates paused", index, time}), kWorkerMs);
        ui.backend->toggleSyncPaused();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", index, time}), kWorkerMs);
        QVERIFY(goOn("authenticated", "idle", people));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", index, time, "Syncing people…"}), kWorkerMs);
        QVERIFY(goOn("authenticated", "albums", people, true)); // with the sidecar gone, nothing of it goes on
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"unreachable", "still", "Can’t reach iCloud", index, time}), kWorkerMs);
        QCOMPARE(ui.backend->backgroundPhase(), QString());
        job->stop();
        worker.holdBuild(false);
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"unreachable", "still", "Can’t reach iCloud"}), kWorkerMs);
        QVERIFY(goOn("authenticated", "idle", none));
        ui.backend->retryAuth();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"connected", "still", "iCloud connected"}), kWorkerMs);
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
        QCOMPARE(button->property("text").toString(), QString("Look at more photos…"));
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
                     QString("It downloads thumbnails of 5,000 photos from iCloud, about 500 MB, and looks for faces in them."));
            QCOMPARE(named(sheet, "indexSheetLeft")->property("text").toString(), QString("2,000 more are left for another time."));
            // An index made with --cpu hasn't got what the graphics card needs.
            QVERIFY(named(sheet, "indexSheetGpu"));
            QVERIFY(named(sheet, "indexSheetGpu")->property("text").toString().endsWith("up to 2.4 GB."));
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
        QTRY_COMPARE_WITH_TIMEOUT(named(ui.root, "peopleIndexStatus")->property("text").toString(), QString("Downloading photos for search: 20 of 5,000"), kWorkerMs);
        QCOMPARE(worker.asked().last(), QString("index --json --fetch-thumbnails --fetch-limit 5000"));
        settle(ui.window);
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
        QCOMPARE(ui.backend->noticeMessage(), QString("Stopped. What is done is kept."));
        QTRY_COMPARE_WITH_TIMEOUT(named(ui.root, "peopleNote")->property("text").toString(), QString("Faces checked in 620 of 648 photos so far"), kWorkerMs);
        ui.warnings.removeIf([](const QString &warning) { return warning.contains("crop-lost"); }); // the fixture's lost picture
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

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
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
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

        ui.picker.nextFiles = {QFINDTESTDATA("../fixtures/cc0/001-matterhorn-sunset.jpg")};
        click(ui.window, add);
        QTRY_COMPARE(ui.backend->totalCount(), 649);
        // An icon's tooltip is its only visible name: it must not wait for a desktop theme
        // that turns hover on (#498).
        QTest::mouseMove(ui.window, sceneRect(info).center().toPoint());
        QTRY_VERIFY(info->property("hovered").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #494: the search field has the bar's room from the title to the icons while it is used, but for
    // what stands before it while it is typed in: how that is read (#566).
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
        const auto atRest = [&] {
            settle(ui.window);
            QCOMPARE(box->width(), resting);
            QVERIFY(badge->isVisible());
            QVERIFY(switcher->isVisible());
            QCOMPARE(sceneRect(heading), title);
        };
        // From the last thing of the title to the first icon, but for the bar's own spacing.
        const auto fills = [&](bool typing) {
            settle(ui.window);
            QVERIFY(!badge->isVisible());
            QVERIFY(!switcher->isVisible());
            auto *count = named(ui.root, "photoCountLabel");
            const QRectF before = sceneRect(count->isVisible() ? count : heading);
            const QRectF field = sceneRect(box);
            const QRectF icon = sceneRect(named(ui.root, "gridInfoButton"));
            const qreal lead = rtl ? before.left() - field.right() : field.left() - before.right();
            const qreal trail = rtl ? field.left() - icon.right() : icon.left() - field.right();
            QVERIFY2(typing ? lead >= 100 : lead >= 0 && lead <= 12, qPrintable(QString::number(lead)));
            QVERIFY2(trail >= 0 && trail <= 12, qPrintable(QString::number(trail)));
            QVERIFY2(typing ? field.width() >= 200 : field.width() > resting, qPrintable(QString::number(field.width())));
            QCOMPARE(area->mapToScene(QPointF()).y(), photosAt); // the photos never move for it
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
        pressKey(ui.window, Qt::Key_Escape);
        atRest();
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS(SearchUiTests)

#include "ui_tests_search.moc"
