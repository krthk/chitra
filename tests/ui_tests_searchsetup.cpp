// Click-through UI tests: getting search ready. Run with `chitra_ui_tests SearchSetupUiTests [testFunction...]`.
#include "ui_test_support.h"
#include "autoindex.h"
#include "indexjob.h"
#include "peoplecontroller.h"
#include "readerjob.h"

#include <QSettings>

class SearchSetupUiTests : public UiTestBase {
    Q_OBJECT

private slots:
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
        worker.status({{"index", "missing"}, {"missing_bytes", QJsonObject{{"model", 756'000'000}, {"face_model", 39'000'000}}}, {"provider", "cuda"}});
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
            QCOMPARE(sheetText("Download"), QString("Downloads about 795 MB first."));
            QCOMPARE(sheetText("Gpu"), QString("Downloads up to 2.4 GB more to use your NVIDIA graphics card."));
            QCOMPARE(sheetText("Private"), QString("Your photos stay on this computer. You can stop at any time and continue later."));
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
            QTRY_COMPARE_WITH_TIMEOUT(state->property("text").toString(), QString("Indexing 300 of 648"), kWorkerMs);
        else
            QTRY_VERIFY_WITH_TIMEOUT(state->property("text").toString().contains("648") || state->property("text").toString().contains(QStringLiteral("٦٤٨")), kWorkerMs);
        if (english)
            QCOMPARE(named(ui.root, "searchStateTitle")->property("text").toString(), QString("Indexing…")); // not "isn't set up yet"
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
        QVERIFY(!named(ui.root, "searchStateTitle") || !named(ui.root, "searchStateTitle")->isVisible());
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
                     QString("Indexing your photos on this computer. Downloads up to 1.1 GB to start."));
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
            QCOMPARE(textOf("searchStateTitle"), QString("Indexing…"));
            QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateIndexStatus"), QString("Indexing 300 of 648"), kWorkerMs);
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
        const QString held = "Indexing paused";
        if (english) {
            QCOMPARE(textOf("searchStateTitle"), QString("Search isn’t ready yet"));
            QCOMPARE(textOf("searchStateText"), held);
            QCOMPARE(textOf("searchStateIndexButton"), QString("Resume Indexing"));
            // #535: with search.index = local, the next start downloads nothing: nothing is promised.
            const QString local = "Indexing paused";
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
        QTest::newRow("known") << QJsonArray{missing, ready} << "Indexing your photos on this computer. Downloads about 2.4 GB.";
        QTest::newRow("known at once") << QJsonArray{ready} << "Indexing your photos on this computer. Downloads about 2.4 GB.";
        QTest::newRow("not yet") << QJsonArray{missing} << "Indexing your photos on this computer.";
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
                                  QString("Indexing your photos on this computer. Downloads up to 1.1 GB to start."), kWorkerMs);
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
    // so, and promise nothing.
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
        const QString menuSays = "Indexing paused while offline";
        auto *cloud = named(ui.root, "syncStatusButton");
        settle(ui.window);
        QTest::mouseMove(ui.window, cloud->mapToScene(QPointF(cloud->width() / 2, cloud->height() / 2)).toPoint());
        const auto tooltip = [&]() -> QObject * {
            auto *tip = ui.window->findChild<QObject *>("syncStatusTip");
            return tip && tip->property("visible").toBool() ? tip : nullptr;
        };
        QTRY_VERIFY_WITH_TIMEOUT(tooltip(), kWorkerMs);
        QCOMPARE(tooltip()->property("text").toString(), QString("Can’t reach iCloud")); // why, and for what, is in the menu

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

        const QString rest = "Indexing paused while offline";
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleNote") && named(ui.root, "peopleNote")->isVisible(), kWorkerMs);
        QCOMPARE(named(ui.root, "peopleNote")->property("text").toString(), "Indexed 600 of 648 photos for faces. " + rest);
        settle(ui.window);
        ui.snapshot("people");

        pressChar(ui.window, '/');
        typeText(ui.window, "\"invoice\"");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchStateTitle") && named(ui.root, "searchStateTitle")->isVisible(), kWorkerMs);
        QCOMPARE(named(ui.root, "searchStateTitle")->property("text").toString(), QString("No photos match"));
        QCOMPARE(named(ui.root, "searchStateText")->property("text").toString(), "Try other words, or remove a part of the search.\n" + rest);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // People showed its own count beside the run's, which is of other photos: two that didn't add up.
    void peopleShowsOneCountWhileIndexing_data() {
        QTest::addColumn<bool>("counted");
        QTest::newRow("some looked at for faces") << true;
        QTest::newRow("none yet") << false;
    }
    void peopleShowsOneCountWhileIndexing() {
        QFETCH(bool, counted);
        std::unique_ptr<SearchWorker> worker;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init(counted ? "people-indexing" : "people-indexing-first", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->status({{"index", "ok"}, {"provider", "cpu"}, {"indexed", 4'000}, {"pending", 1'000}});
            worker->build({QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 200}, {"total", 1'000}}});
            worker->holdBuild(true);
            if (!seedPeopleCatalog(dataDir, rootDir))
                return false;
            if (counted)
                worker->people(peopleCounts(), 600);
            else
                worker->fail("faces_missing", 18);
            return execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }));
        click(ui.window, named(ui.root, "navPeople"));
        const auto textOf = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };
        QTRY_COMPARE_WITH_TIMEOUT(textOf("peopleIndexStatus"), QString("Indexing 4,200 of 5,000"), kWorkerMs);
        QCOMPARE(ui.backend->people()->problem(), counted ? QString() : QString("no-faces"));
        QCOMPARE(textOf("peopleNote"), QString());
        QCOMPARE(textOf("peopleIndexButton"), QString("Stop"));
        settle(ui.window);
        ui.snapshot("people");
        // Stopped, it says how far the faces are.
        click(ui.window, named(ui.root, "peopleIndexButton"));
        QTRY_COMPARE_WITH_TIMEOUT(textOf("peopleNote"), QString(counted ? "Indexed 600 of 648 photos for faces. Indexing paused" : "Indexing paused"), kWorkerMs);
        QCOMPARE(textOf("peopleIndexStatus"), QString());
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
            << "No photos here yet. They’ll be indexed as they arrive." << "";
        QTest::newRow("offline") << QByteArray("auto") << image
            << "Indexing paused while offline" << "";
        QTest::newRow("not allowed") << QByteArray("local") << image
            << "Some photos aren’t indexed. Automatic downloads are off." << "Index More Photos…";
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
        ui.warnings.removeIf([](const QString &line) { return line.contains("This photo isn’t downloaded, and iCloud can’t be reached."); });
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void searchSaysWhyItIsNotReady_data() {
        QTest::addColumn<bool>("battery");
        QTest::addColumn<QString>("problem");
        QTest::addColumn<QString>("title");
        QTest::addColumn<QString>("detail");
        QTest::addColumn<QString>("button");
        QTest::newRow("on a low battery") << true << "" << "Search isn’t ready yet" << "Indexing paused, battery is low" << "Resume Indexing";
        QTest::newRow("no network") << false << "download_failed" << "Search isn’t ready yet"
                                    << "Couldn’t download search files. Check your connection and try again." << "Retry Indexing";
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
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        auto *menu = popup->property("contentItem").value<QQuickItem *>();
        click(ui.window, named(ui.root, "syncStatusButton"));
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        settle(ui.window); // laid out
        QCOMPARE(named(menu, "indexHeldLabel")->property("text").toString(), detail);
        QCOMPARE(named(menu, "indexResumeAction")->property("text").toString(), button);
        QCOMPARE(tabbed(ui.window, menu), shownActions(menu));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);
        // The user can have it all the same.
        worker->holdBuild(true);
        click(ui.window, named(ui.root, "searchStateIndexButton"));
        QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateTitle"), QString("Indexing…"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(worker->asked().filter("index --json").size(), battery ? 1 : 2, kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The menu's actions from the top, as shown.
    static QStringList shownActions(QQuickItem *menu) {
        QList<std::pair<qreal, QString>> found;
        for (auto *item : menu->findChildren<QQuickItem *>()) {
            if (item->objectName().endsWith("Action") && item->isVisible() && item->isEnabled())
                found.append({item->mapToItem(menu, QPointF()).y(), item->objectName()});
        }
        std::sort(found.begin(), found.end());
        QStringList names;
        for (const auto &[y, name] : found)
            names << name;
        return names;
    }
    // And as Home and then Tab go through them.
    static QStringList tabbed(QQuickWindow *window, QQuickItem *menu) {
        pressKey(window, Qt::Key_Home);
        QStringList names;
        for (qsizetype i = 0, count = shownActions(menu).size(); i < count; ++i) {
            if (i > 0)
                pressKey(window, Qt::Key_Tab); // past the last one it would close the menu
            names << (window->activeFocusItem() ? window->activeFocusItem()->objectName() : QString());
        }
        return names;
    }

    // #789: a full cache says so, and the menu opens the setting that raises its limit.
    void aFullCacheOffersItsLimit() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        std::unique_ptr<SearchWorker> worker;
        UiHarness ui;
        ui.autoIndex = true;
        ui.configText = "[cache]\nlimit_gb = 2\n";
        QVERIFY(ui.init("auto-index-room", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->makeIndex();
            worker->status({{"index", "ok"}, {"provider", "cpu"}, {"pending", 0},
                            {"text", QJsonObject{{"waiting", 30}, {"needs_larger", 30}}}});
            return seedPeopleCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                                        "VALUES ('big', 'original', 'originals/big', 2140000000, 1790000000000);");
        }, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->autoIndex()->property("waitingFor").toString(), QString("room"), kWorkerMs);
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        auto *menu = popup->property("contentItem").value<QQuickItem *>();
        click(ui.window, named(ui.root, "syncStatusButton"));
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        settle(ui.window); // laid out
        QCOMPARE(named(menu, "indexHeldLabel")->property("text").toString(), QString("Indexing paused, cache is full"));
        QVERIFY(!named(menu, "indexResumeAction")->isVisible());
        QCOMPARE(tabbed(ui.window, menu), shownActions(menu));
        ui.snapshot("full");
        click(ui.window, named(menu, "indexRaiseCacheAction"));
        auto *preferences = ui.window->findChild<QObject *>("preferencesDialog");
        QVERIFY(preferences);
        QTRY_VERIFY_WITH_TIMEOUT(preferences->property("opened").toBool(), kWorkerMs);
        QVERIFY(!popup->property("visible").toBool());
    }

    // #994: the setting for more accurate search is there once the computer is known to be able, and says how far its model is.
    void preferencesSayWhetherPhotosCanBeChecked_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QSize>("window");
        QTest::newRow("en") << "en" << false << QSize(1100, 700);
        QTest::newRow("de, small") << "de" << true << QSize(720, 480);
        QTest::newRow("ar") << "ar" << true << QSize(1100, 700);
    }

    void preferencesSayWhetherPhotosCanBeChecked() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, window);
        const auto translated = [](const char *text) { return QCoreApplication::translate("ReaderJob", text); };
        UiHarness ui;
        ui.reader = chitra::Backend::Options::Reader::Get;
        QVERIFY(ui.init("check-setting-" + language, language, light, seedMultiYearCatalog));
        ui.window->resize(window);
        QTRY_COMPARE(ui.root->size().toSize(), window);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.readerStatus({{"usable", false}, {"reason", "no_gpu"}});
        worker.readerGets({QJsonObject{{"event", "download"}, {"done_bytes", 1'240'000'000}, {"total_bytes", qint64(4'266'562'966)}}});
        worker.holdReader(true);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        const auto status = [&] {
            auto *line = named(ui.root, "settingStatus_search.check");
            return line && line->isVisible() ? line->property("text").toString() : QString();
        };
        const auto openOrClose = [&](bool open) {
            pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
            return QTest::qWaitFor([&] { return dialog->property(open ? "opened" : "visible").toBool() == open; }, kWorkerMs);
        };
        QVERIFY(!ui.backend->hasReaderJob());

        // It isn't there before that is known.
        worker.hold(true);
        QVERIFY(openOrClose(true));
        auto *toggle = named(ui.root, "settingToggle_search.check");
        auto *row = named(ui.root, "setting_search.check");
        QTRY_COMPARE_WITH_TIMEOUT(worker.readerQuestions().size(), 1, kWorkerMs);
        QVERIFY(!row->isVisible());
        worker.hold(false);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->readerJob()->isAsking(), kWorkerMs);
        QVERIFY(!row->isVisible());
        ui.snapshot("absent");

        // Asked again each time it opens.
        QVERIFY(openOrClose(false));
        worker.readerIsMissing();
        QVERIFY(openOrClose(true));
        QTRY_VERIFY_WITH_TIMEOUT(row->isVisible(), kWorkerMs);
        QVERIFY(toggle->isEnabled());
        QVERIFY(!named(ui.root, "settingRestartNote_search.check")->isVisible());
        QCOMPARE(status(), QString());
        QCOMPARE(worker.asked(), QStringList({"reader status", "reader status"}));
        QVERIFY(worker.readers().isEmpty());

        click(ui.window, named(ui.root, "preferencesSection_search"));
        settle(ui.window);
        toggle->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Space);
        QVERIFY(toggle->property("on").toBool());
        const QString downloading = translated("Downloading… %1 of %2")
                                        .arg(chitra::indexworker::sized(1'240'000'000), chitra::indexworker::sized(4'266'562'966));
        QTRY_COMPARE_WITH_TIMEOUT(status(), downloading, kWorkerMs);
        QVERIFY(toggle->hasActiveFocus()); // it stays usable all the while
        settle(ui.window);
        auto *line = named(ui.root, "settingStatus_search.check");
        auto *page = named(ui.root, "preferencesSettings");
        QVERIFY(sceneRect(page).contains(sceneRect(line)));
        QVERIFY(!sceneRect(line).intersects(sceneRect(toggle)));
        ui.snapshot("downloading");
        // Nothing over the photos.
        QCOMPARE(ui.backend->noticeMessage(), QString());
        worker.holdReader(false);
        QTRY_COMPARE_WITH_TIMEOUT(status(), translated("Ready"), kWorkerMs);
        settle(ui.window);
        ui.snapshot("ready");
        QVERIFY(toggle->hasActiveFocus());

        pressKey(ui.window, Qt::Key_Space);
        QCOMPARE(status(), QString());
        QVERIFY(toggle->isEnabled() && !toggle->property("on").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(ui.dir.filePath("data/models/qwen3-vl-reranker-2b")), kWorkerMs);
        QVERIFY(ui.notices.isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Where it can't be used there is no row, unless it is on: then it says why and can be turned off, and goes.
    void preferencesHaveCheckingOnlyWhereItWorks_data() {
        QTest::addColumn<QJsonObject>("status");
        QTest::addColumn<QString>("text");
        const auto cannot = [](const char *reason) { return QJsonObject{{"usable", false}, {"reason", reason}}; };
        QTest::newRow("no GPU") << cannot("no_gpu") << "Needs an NVIDIA graphics card.";
        QTest::newRow("old driver") << cannot("old_driver") << "Needs NVIDIA driver 580 or newer.";
        QTest::newRow("old GPU") << cannot("old_gpu") << "Needs a newer NVIDIA graphics card.";
        QTest::newRow("small GPU") << cannot("gpu_memory") << "Needs a graphics card with more memory.";
        QTest::newRow("nothing indexed") << QJsonObject{{"exit", 2}} << "Available once your photos are indexed.";
        QTest::newRow("no uv") << QJsonObject() << "Needs uv, a free tool that isn’t installed yet.";
        QTest::newRow("sample library") << QJsonObject() << "The sample library can’t be searched by content";
    }

    void preferencesHaveCheckingOnlyWhereItWorks() {
        QFETCH(QJsonObject, status);
        QFETCH(QString, text);
        const QByteArrayView tag(QTest::currentDataTag());
        UiHarness ui;
        ui.reader = chitra::Backend::Options::Reader::Get;
        ui.demo = tag == "sample library";
        QVERIFY(ui.init("check-absent", "en", false, seedMultiYearCatalog));
        SearchWorker worker(ui.dir.filePath("data"));
        worker.readerStatus(status);
        if (tag == "nothing indexed")
            worker.removeIndex();
        const QByteArray path = qgetenv("PATH");
        const auto restore = qScopeGuard([&] { qputenv("PATH", path); });
        if (tag == "no uv") {
            qunsetenv("CHITRA_INDEX_WORKER");
            qputenv("PATH", ui.dir.path().toUtf8());
        }
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("opened").toBool(), kWorkerMs);
        chitra::ReaderJob *job = ui.backend->readerJob();
        QTRY_VERIFY_WITH_TIMEOUT(!job->isAsking(), kWorkerMs);
        QCOMPARE(job->statusText(), text);
        auto *row = named(ui.root, "setting_search.check");
        auto *toggle = named(ui.root, "settingToggle_search.check");
        QVERIFY(!row->isVisible());

        ui.backend->setSetting("search.check", true); // as in config.toml
        QVERIFY(row->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(!job->isAsking(), kWorkerMs);
        auto *line = named(ui.root, "settingStatus_search.check");
        QVERIFY(line->isVisible());
        QCOMPARE(line->property("text").toString(), text);
        QVERIFY(worker.readers().isEmpty());
        toggle->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(toggle->isEnabled());
        pressKey(ui.window, Qt::Key_Space);
        QVERIFY(!ui.backend->readerJob()->isReady() && !toggle->property("on").toBool());
        QVERIFY(!row->isVisible());
        QVERIFY(named(ui.root, "preferencesSections")->hasActiveFocus());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The last answer is remembered, so the row doesn't come and go as Preferences opens. A new one corrects it.
    void preferencesRememberWhetherPhotosCanBeChecked() {
        UiHarness ui;
        ui.reader = chitra::Backend::Options::Reader::Get;
        QString ini;
        QVERIFY(ui.init("check-remembered", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            ini = QDir(dataDir).filePath("settings.ini");
            QSettings(ini, QSettings::IniFormat).setValue("search/check_compatible", true);
            return seedMultiYearCatalog(dataDir, rootDir);
        }));
        const auto remembered = [&] { return QSettings(ini, QSettings::IniFormat).value("search/check_compatible").toBool(); };
        SearchWorker worker(ui.dir.filePath("data"));
        worker.readerStatus({{"usable", false}, {"reason", "no_gpu"}});
        worker.hold(true);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        const auto openOrClose = [&](bool open) {
            pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
            return QTest::qWaitFor([&] { return dialog->property(open ? "opened" : "visible").toBool() == open; }, kWorkerMs);
        };
        QVERIFY(openOrClose(true));
        auto *row = named(ui.root, "setting_search.check");
        auto *toggle = named(ui.root, "settingToggle_search.check");
        auto *line = named(ui.root, "settingStatus_search.check");
        chitra::ReaderJob *job = ui.backend->readerJob();
        QVERIFY(job->isAsking());
        QVERIFY(row->isVisible() && toggle->isEnabled() && !line->isVisible());

        // No such card any more. The keyboard was in that row.
        toggle->forceActiveFocus(Qt::TabFocusReason);
        worker.hold(false);
        QTRY_VERIFY_WITH_TIMEOUT(!row->isVisible(), kWorkerMs);
        QVERIFY(named(ui.root, "preferencesSections")->hasActiveFocus());
        QTRY_VERIFY_WITH_TIMEOUT(!remembered(), kWorkerMs);

        // There is one again, and the next opening doesn't wait for the answer.
        QVERIFY(openOrClose(false));
        worker.readerIsMissing();
        QVERIFY(openOrClose(true));
        QTRY_VERIFY_WITH_TIMEOUT(row->isVisible(), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(remembered(), kWorkerMs);
        QVERIFY(openOrClose(false));
        worker.hold(true);
        QVERIFY(openOrClose(true));
        QVERIFY(job->isAsking() && row->isVisible());
        // Turned on before that.
        worker.readerStatus({{"usable", false}, {"reason", "old_driver"}});
        toggle->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Space);
        QCOMPARE(line->property("text").toString(), QString("Preparing…"));
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(line->property("text").toString(), QString("Needs NVIDIA driver 580 or newer."), kWorkerMs);
        QVERIFY(row->isVisible() && toggle->hasActiveFocus());
        QVERIFY(worker.readers().isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // What failed has a button in its row, for the mouse and the keyboard. And a switch that is on can be turned off, also
    // where it can't work.
    void preferencesRetryTheModel_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QSize>("window");
        QTest::addColumn<bool>("keyboard");
        QTest::newRow("en") << "en" << false << QSize(1100, 700) << false;
        QTest::newRow("de, small") << "de" << true << QSize(720, 480) << true;
        QTest::newRow("ar") << "ar" << true << QSize(1100, 700) << true;
    }

    void preferencesRetryTheModel() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, window);
        QFETCH(bool, keyboard);
        const auto translated = [](const char *text) { return QCoreApplication::translate("ReaderJob", text); };
        UiHarness ui;
        ui.reader = chitra::Backend::Options::Reader::Get;
        QVERIFY(ui.init("check-retry-" + language, language, light, seedMultiYearCatalog));
        ui.window->resize(window);
        QTRY_COMPARE(ui.root->size().toSize(), window);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.readerIsMissing();
        worker.readerFails("self_check_failed", 23);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        const auto openOrClose = [&](bool open) {
            pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
            return QTest::qWaitFor([&] { return dialog->property(open ? "opened" : "visible").toBool() == open; }, kWorkerMs);
        };
        const auto status = [&] { return named(ui.root, "settingStatus_search.check")->property("text").toString(); };
        QVERIFY(openOrClose(true));
        auto *toggle = named(ui.root, "settingToggle_search.check");
        auto *retry = named(ui.root, "settingRetry_search.check");
        QVERIFY(toggle && retry);
        QTRY_VERIFY_WITH_TIMEOUT(toggle->isVisible(), kWorkerMs);
        QVERIFY(!retry->isVisible());
        click(ui.window, named(ui.root, "preferencesSection_search"));
        settle(ui.window);
        click(ui.window, toggle);
        QTRY_COMPARE_WITH_TIMEOUT(status(), translated("Couldn’t set up checking on this graphics card. See Diagnostics."), kWorkerMs);
        QTRY_VERIFY(retry->isVisible());
        const QString part = ui.dir.filePath("data/models/qwen3-vl-reranker-2b/revision/model.safetensors.part");
        QVERIFY(QFile::exists(part));
        worker.readerGets({});
        worker.holdReader(true);

        // Opening Preferences again starts nothing.
        QVERIFY(openOrClose(false));
        QVERIFY(openOrClose(true));
        QVERIFY(retry->isVisible());
        QCOMPARE(worker.asked(), QStringList({"reader status", "reader status", "reader get"}));

        if (keyboard) {
            toggle->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
            QTRY_VERIFY(retry->hasActiveFocus());
        } else {
            click(ui.window, named(ui.root, "preferencesSection_search"));
        }
        settle(ui.window);
        auto *page = named(ui.root, "preferencesSettings");
        QVERIFY(sceneRect(page).contains(sceneRect(retry)));
        QVERIFY(!sceneRect(retry).intersects(sceneRect(toggle)));
        QVERIFY(!sceneRect(retry).intersects(sceneRect(named(ui.root, "settingStatus_search.check"))));
        ui.snapshot("failed");
        if (keyboard)
            pressKey(ui.window, Qt::Key_Return);
        else
            click(ui.window, retry);
        QTRY_COMPARE_WITH_TIMEOUT(worker.readers().size(), 2, kWorkerMs);
        QVERIFY(!retry->isVisible());
        QVERIFY(toggle->hasActiveFocus());
        QVERIFY(QFile::exists(part)); // it goes on with that
        worker.holdReader(false);
        QTRY_COMPARE_WITH_TIMEOUT(status(), translated("Ready"), kWorkerMs);
        QCOMPARE(worker.asked(), QStringList({"reader status", "reader status", "reader get", "reader status", "reader get"}));

        // Another graphics card since, or none: on, but not to be used.
        click(ui.window, toggle);
        QVERIFY(!toggle->property("on").toBool());
        worker.readerStatus({{"usable", false}, {"reason", "no_gpu"}});
        click(ui.window, toggle);
        QTRY_COMPARE_WITH_TIMEOUT(status(), translated("Needs an NVIDIA graphics card."), kWorkerMs);
        QVERIFY(toggle->isEnabled() && toggle->property("on").toBool());
        click(ui.window, toggle);
        QTRY_VERIFY(!toggle->property("on").toBool());
        QVERIFY(!toggle->isVisible());
        QVERIFY(ui.notices.isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Retry goes while the keyboard is on it, as when config.toml says off: its switch has the keyboard then.
    void preferencesRetryGoesWithoutAClick() {
        UiHarness ui;
        ui.reader = chitra::Backend::Options::Reader::Get;
        QVERIFY(ui.init("check-retry-goes", "en", false, seedMultiYearCatalog));
        SearchWorker worker(ui.dir.filePath("data"));
        worker.readerIsMissing();
        worker.readerFails("download_failed", 13);
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("opened").toBool(), kWorkerMs);
        auto *toggle = named(ui.root, "settingToggle_search.check");
        auto *retry = named(ui.root, "settingRetry_search.check");
        ui.backend->setSetting("search.check", true);
        QTRY_VERIFY_WITH_TIMEOUT(retry->isVisible(), kWorkerMs);
        retry->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(retry->hasActiveFocus());
        ui.backend->setSetting("search.check", false);
        QTRY_VERIFY_WITH_TIMEOUT(!retry->isVisible(), kWorkerMs);
        QVERIFY(toggle->isVisible() && toggle->hasActiveFocus());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // CHITRA_SEARCH_CHECK has it on: the switch is locked, but what failed can be tried again, and the keyboard keeps its place.
    void preferencesRetryUnderTheEnvironment() {
        const QByteArray saved = qgetenv("CHITRA_SEARCH_CHECK");
        const auto restore = qScopeGuard([&] { saved.isNull() ? qunsetenv("CHITRA_SEARCH_CHECK") : qputenv("CHITRA_SEARCH_CHECK", saved); });
        qputenv("CHITRA_SEARCH_CHECK", "1");
        UiHarness ui;
        ui.reader = chitra::Backend::Options::Reader::Get;
        std::unique_ptr<SearchWorker> worker;
        QVERIFY(ui.init("check-locked", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            if (!seedMultiYearCatalog(dataDir, rootDir))
                return false;
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->readerIsMissing();
            worker->readerFails("download_failed", 13);
            return true;
        }));
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->hasReaderJob() && ui.backend->readerJob()->hasFailed(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("opened").toBool(), kWorkerMs);
        auto *toggle = named(ui.root, "settingToggle_search.check");
        auto *retry = named(ui.root, "settingRetry_search.check");
        auto *line = named(ui.root, "settingStatus_search.check");
        QVERIFY(toggle->property("on").toBool() && !toggle->isEnabled());
        QVERIFY(named(ui.root, "settingLockedNote_search.check")->isVisible());
        QVERIFY(line->isVisible());
        QCOMPARE(line->property("text").toString(), QString("Couldn’t download. Chitra tries again the next time it starts."));
        for (int i = 0; i < 30 && !retry->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(retry->hasActiveFocus());
        QVERIFY(sceneRect(named(ui.root, "preferencesSettings")).contains(sceneRect(retry)));
        ui.snapshot("failed");
        worker->readerGets({});
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(!retry->isVisible());
        QVERIFY(named(ui.root, "preferencesSections")->hasActiveFocus());
        QTRY_COMPARE_WITH_TIMEOUT(line->property("text").toString(), QString("Ready"), kWorkerMs);
        QCOMPARE(worker->asked(), QStringList({"reader status", "reader get", "reader status", "reader get"}));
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
        auto *button = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, button);
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        auto *menu = popup->property("contentItem").value<QQuickItem *>();
        // The state, whether the cloud has its dot, and the menu's lines from the top.
        const auto shown = [&] {
            QStringList out{header->property("coreState").toString(), named(ui.root, "syncDot")->isVisible() ? "dot" : "plain"};
            for (const char *name : {"syncStatusLabel", "uploadStatusLabel", "indexStatusLabel", "indexTimeLabel", "backgroundStatusLabel"}) {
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
        const QString index = "Indexing 12,000 of 67,000", time = "About 46 minutes left in this step";
        using Lines = QStringList;
        QCOMPARE(shown(), (Lines{"connected", "plain", "iCloud connected"}));

        // What the sidecar does after a sync. That isn't a sync: the next can start any time.
        QVERIFY(goOn("authenticated", "idle", people));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "dot", "iCloud connected", "Syncing people…"}), kWorkerMs);
        QVERIFY(!ui.backend->syncBusy());
        QVERIFY(named(menu, "syncRefreshAction")->isEnabled());
        QVERIFY(goOn("authenticated", "idle", {{"phase", "media_types"}, {"done", 25}, {"total", 60'000}}));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "dot", "iCloud connected", "Updating photo details: 25 of 60,000"}), kWorkerMs);
        for (const int done : {3'000, 3'025}) {
            QVERIFY(goOn("authenticated", "idle", details(done)));
            ui.backend->refreshNow();
            QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "dot", "iCloud connected", "Updating photo details: " + QLocale(QLocale::English).toString(done) + " of 60,000"}), kWorkerMs);
        }

        // Indexing comes before it, and a sync has the headline.
        SearchWorker worker(ui.dir.filePath("data"));
        worker.status({{"index", "missing"}, {"provider", "cpu"}});
        worker.build({QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 12'000}, {"total", 67'000}, {"rate", 20.0}}});
        worker.holdBuild(true);
        chitra::IndexJob *job = ui.backend->indexJob();
        job->check("");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(job->start());
        const QString photos = "Updating photo details: 3,025 of 60,000";
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "dot", "iCloud connected", index, time, photos}), kWorkerMs);
        QVERIFY(named(menu, "indexStopAction")->isVisible());
        settle(ui.window);
        ui.snapshot("index");
        // The keyboard goes through the actions in the order they are shown.
        QCOMPARE(shownActions(menu), (QStringList{"indexStopAction", "syncRefreshAction", "syncUpdatesAction", "signOutAction"}));
        QCOMPARE(tabbed(ui.window, menu), shownActions(menu));
        // The same to a screen reader; the tooltip has the headline only.
        QAccessibleInterface *spoken = QAccessible::queryAccessibleInterface(button);
        QCOMPARE(spoken->text(QAccessible::Name), QString("iCloud status: Working in the background"));
        QCOMPARE(spoken->text(QAccessible::Description), (Lines{"iCloud connected", index, time, photos, "Show account and sync details"}).join('\n'));
        QCOMPARE(ui.window->findChild<QObject *>("syncStatusTip")->property("text").toString(), index); // what the dot is for: the menu has the rest
        // Files that wait don't take the headline, and come before the index and its time.
        const auto upload = [&](const QString &state) {
            return syncStatusState(script.path(), "authenticated", "idle", false, 0, {{"background", details(3'025)},
                {"events", QJsonArray{QJsonObject{{"event", "upload_state"}, {"upload_id", 1}, {"state", state}}}}});
        };
        QVERIFY(upload("queued"));
        ui.backend->refreshNow();
        const QString waiting = "1 upload waiting for iCloud"; // this sidecar offers no uploads
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "dot", "iCloud connected", waiting, index, time, photos}), kWorkerMs);
        QCOMPARE(spoken->text(QAccessible::Description), (Lines{"iCloud connected", waiting, index, time, photos, "Show account and sync details"}).join('\n'));
        QVERIFY(upload("discarded"));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "dot", "iCloud connected", index, time, photos}), kWorkerMs);
        QVERIFY(goOn("authenticated", "albums", details(3'025)));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"syncing", "dot", "Syncing albums…", index, time, photos}), kWorkerMs);
        settle(ui.window);
        ui.snapshot("sync");

        // Paused or without iCloud, that is what matters; search goes on by itself.
        QVERIFY(goOn("authenticated", "idle", none));
        ui.backend->toggleSyncPaused();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"paused", "plain", "Sync paused", index, time}), kWorkerMs);
        ui.backend->toggleSyncPaused();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "dot", "iCloud connected", index, time}), kWorkerMs);
        QVERIFY(goOn("authenticated", "idle", people));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "dot", "iCloud connected", index, time, "Syncing people…"}), kWorkerMs);
        QVERIFY(goOn("authenticated", "albums", people, true)); // with the sidecar gone, nothing of it goes on
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"unreachable", "plain", "Can’t reach iCloud", index, time}), kWorkerMs);
        QCOMPARE(ui.backend->backgroundPhase(), QString());
        job->stop();
        worker.holdBuild(false);
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"unreachable", "plain", "Can’t reach iCloud"}), kWorkerMs);
        QVERIFY(goOn("authenticated", "idle", none));
        ui.backend->retryAuth();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"connected", "plain", "iCloud connected"}), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS(SearchSetupUiTests)

#include "ui_tests_searchsetup.moc"
