// Click-through UI tests: app. Run with `chitra_ui_tests AppUiTests [testFunction...]`.
#include "ui_test_support.h"

#include <QSettings>

#include "recorder.h"
#include "recordprobe.h"

class AppUiTests : public UiTestBase {
    Q_OBJECT

private slots:
    // The paced run (docs/qa.md) is worth nothing if it doesn't hold input back, and no other test would notice.
    void pacedInputWaitsForTheApp() {
        const int paceMs = qEnvironmentVariableIntValue("CHITRA_TEST_PACE_MS");
        struct Window : QQuickWindow {
            QTimer work;
            int early = 0, late = 0;
            void note() { ++(work.isActive() ? early : late); }
            void mousePressEvent(QMouseEvent *) override { note(); }
            void keyPressEvent(QKeyEvent *) override { note(); }
        } window;
        window.resize(100, 100);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        window.work.setSingleShot(true);
        const int before = AtSpeed::waits;
        const auto waits = [&] { return AtSpeed::waits - before; };

        window.work.start(qMax(1, paceMs / 3));
        QTest::mousePress(&window, Qt::LeftButton, Qt::NoModifier, QPoint(50, 50));
        QCOMPARE(waits(), paceMs > 0 ? 1 : 0);
        window.work.start(qMax(1, paceMs / 3));
        pressKey(&window, Qt::Key_Right);
        QCOMPARE(waits(), paceMs > 0 ? 2 : 0);
        QCOMPARE(window.early + window.late, 2);
        if (paceMs > 0)
            QCOMPARE(window.late, 2);

        const int held = waits();
        {
            const AtSpeed atOnce;
            QTest::mouseRelease(&window, Qt::LeftButton, Qt::NoModifier, QPoint(50, 50));
            pressKey(&window, Qt::Key_Right);
        }
        QCOMPARE(waits(), held);
        typeText(&window, "word");
        QCOMPARE(waits(), held + (paceMs > 0 ? 1 : 0));
    }

    // Go to date (#41): Ctrl+G opens a box loaded on first use; it reads the date back as
    // you type, refuses one that doesn't exist, and Return focuses the first photo on or
    // after it (shown, with its pixels) so the arrows carry on from there. Works from
    // Months, falls back to the newest photo with a notice, and reopens after closing.
    void goToDateBox_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QString>("typed");
        QTest::newRow("dark-en") << QString("en") << false << QString("Mar 2019");
        QTest::newRow("light-da") << QString("da") << true << QString("15. marts 2019");
        QTest::newRow("light-ar-rtl") << QString("ar") << true << QString("2019-03");
    }

    void goToDateBox() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QString, typed);
        const bool rtl = language == "ar";
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        const auto focusedKey = [&] { return ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()); };

        // Nothing of the box exists until it is first opened.
        auto *dialog = ui.window->findChild<QObject *>("goToDateDialog");
        auto *loader = dialog ? dialog->findChild<QQuickItem *>("goToDateLoader") : nullptr;
        QVERIFY(dialog && loader);
        QVERIFY(!loader->property("item").value<QObject *>());

        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *field = named(ui.root, "goToDateField");
        auto *hint = named(ui.root, "goToDateHint");
        auto *goButton = named(ui.root, "goToDateButton");
        auto *cancelButton = named(ui.root, "goToDateCancelButton");
        QVERIFY(field && hint && goButton && cancelButton);
        for (const auto *button : {goButton, cancelButton}) // painted over all of it
            QCOMPARE(button->property("background").value<QQuickItem *>()->height(), 34.0);
        QTRY_VERIFY(field->hasActiveFocus());

        // Typing goes to the box, not to the bare-key shortcuts (S would hide the sidebar).
        typeText(ui.window, "s");
        QCOMPARE(field->property("text").toString(), QString("s"));
        QVERIFY(named(ui.root, "sidebar")->isVisible());

        // A date that doesn't exist says why, and neither Return nor Go does anything.
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        typeText(ui.window, "2019-02-30");
        QTRY_COMPARE(hint->property("text").toString(), ui.backend->describeDate("2019-02-30").value("text").toString());
        QVERIFY(hint->property("text").toString().contains(QLocale().toString(QDate(2019, 2, 1), "MMMM yyyy")));
        QVERIFY(!goButton->isEnabled());
        const QString before = focusedKey();
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(dialog->property("opened").toBool());
        QCOMPARE(focusedKey(), before);

        // The date as understood, in the language's own words.
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        typeText(ui.window, typed);
        const QDate march15(2019, 3, 15);
        const QString understood = typed.count(' ') == 2 ? QLocale().toString(march15, QLocale::LongFormat)
                                                          : QLocale().toString(march15, "MMMM yyyy");
        QTRY_COMPARE(hint->property("text").toString(), understood);
        QVERIFY(goButton->isEnabled());
        settle(ui.window);
        // RTL puts Go on the left of Cancel.
        QCOMPARE(goButton->mapToScene(QPointF()).x() < cancelButton->mapToScene(QPointF()).x(), rtl);
        QVERIFY(ui.snapshot("go-to-date-box"));

        // Return lands on March 2019's first photo, shown with its own (red) pixels.
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(!dialog->property("visible").toBool());
        QCOMPARE(focusedKey(), QString("icloud|2019-03-0"));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 red after go to date");
        QVERIFY(ui.backend->noticeMessage().isEmpty());
        // An arrow handled before the jump's second positioning (queued with Qt.callLater)
        // must not be undone by it: April's photo above March's heading stays in view. Keys
        // sent here are delivered at once, so the jump and the step are made directly.
        QVERIFY(ui.backend->goToDate(typed));
        ui.backend->moveFocusRow(-1);
        const QString above = focusedKey();
        QVERIFY2(above.startsWith("icloud|2019-04-"), qPrintable(above));
        QCoreApplication::processEvents();
        settle(ui.window);
        QVERIFY2(ui.visibleTile(above), qPrintable(above + " scrolled out of view"));
        // Nor may a month picked on the timeline rail put March back on the rail.
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYearMonth", Q_ARG(QVariant, 2019),
                                          Q_ARG(QVariant, 3), Q_ARG(QVariant, QString())));
        QCOMPARE(focusedKey(), QString("icloud|2019-03-0"));
        ui.backend->moveFocusRow(-1);
        QCOMPARE(focusedKey(), above);
        QCoreApplication::processEvents();
        QCOMPARE(gridArea->property("activeMonth").toInt(), 4);
        pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(focusedKey(), QString("icloud|2019-03-0"));
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(focusedKey(), QString("icloud|2019-03-1"));

        // Ctrl+G again reopens it (#278's trap), with the last date selected; Ctrl+G closes it
        // and, pressed straight away, opens it again.
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(field->hasActiveFocus());
        QCOMPARE(field->property("selectedText").toString(), typed);
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QVERIFY(!dialog->property("visible").toBool());
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QVERIFY(dialog->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QCOMPARE(focusedKey(), QString("icloud|2019-03-1"));

        // From Months: Days opens at the photo. Typed by mouse-and-keyboard: Go clicked.
        pressChar(ui.window, '2');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(field->hasActiveFocus());
        typeText(ui.window, "2018-06-02");
        QTRY_VERIFY(goButton->isEnabled());
        click(ui.window, goButton);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QCOMPARE(focusedKey(), QString("icloud|2018-06-0")); // 15 June: the next day with photos
        ui.verifyTileRenderedColor("icloud|2018-06-0", isGreenPixel, "June 2018 after go to date");
        QTRY_VERIFY(named(ui.root, "noticeToast")->isVisible());

        // After the newest photo: the newest, and a notice. Typed at once, with no pause after
        // Ctrl+G, and an arrow at once after Return: no key falls between box and grid.
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        typeText(ui.window, "2031");
        QCOMPARE(field->property("text").toString(), QString("2031"));
        pressKey(ui.window, Qt::Key_Return);
        pressKey(ui.window, Qt::Key_Right);
        QVERIFY(!dialog->property("visible").toBool());
        QCOMPARE(focusedKey(), QString("icloud|2026-12-1"));
        QVERIFY(!ui.backend->noticeMessage().isEmpty());
        pressKey(ui.window, Qt::Key_Left);
        QCOMPARE(focusedKey(), QString("icloud|2026-12-0"));
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest photo after go to date");
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        click(ui.window, cancelButton);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QCOMPARE(focusedKey(), QString("icloud|2026-12-0"));

        // Each jump is a history step: Back returns to June 2018.
        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_COMPARE(focusedKey(), QString("icloud|2018-06-0"));

        // From a focused sidebar row: Esc gives the row its focus back; a jump hands the keys
        // to the grid, so Return opens the photo rather than the row's view.
        auto *recentRow = named(ui.root, "navRecent");
        QVERIFY(recentRow);
        recentRow->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(recentRow->hasActiveFocus());
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QVERIFY(dialog->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(!dialog->property("visible").toBool());
        QTRY_VERIFY(recentRow->hasActiveFocus());
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        typeText(ui.window, "2019-03-15");
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(!dialog->property("visible").toBool());
        QTRY_COMPARE(ui.window->activeFocusItem(), named(ui.root, "gridArea"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|2019-03-0"));

        // Ctrl+G does nothing over a photo, on the map or in an empty view.
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(!dialog->property("visible").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        pressChar(ui.window, 'P');
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(!dialog->property("visible").toBool());
        pressChar(ui.window, 'P');
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        ui.backend->setView("edited"); // the fixture has no edited photos
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(!dialog->property("visible").toBool());

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Preferences (Q31): an in-window sheet loaded on first open, one control per setting,
    // keyboard-first, saving to config.toml as you go.
    void applicationMenu_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<bool>("demo");
        QTest::newRow("dark-en") << QString("en") << false << false;
        QTest::newRow("light-da") << QString("da") << true << false;
        QTest::newRow("light-ar-rtl") << QString("ar") << true << false;
        QTest::newRow("demo") << QString("en") << false << true;
    }

    void applicationMenu() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(bool, demo);
        UiHarness ui;
        ui.demo = demo;
        const auto seed = [&](const QString &dataDir, const QString &rootDir) {
            if (!demo)
                return seedMultiYearCatalog(dataDir, rootDir);
            return chitra::demo::installSampleLibrary(
                chitra::demo::findSampleLibrary(QCoreApplication::applicationDirPath()),
                dataDir, QDir(rootDir).filePath("cache"), nullptr);
        };
        QVERIFY(ui.init("app-menu-" + QString::fromLatin1(QTest::currentDataTag()),
                        language, light, seed));
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QVERIFY(button && menu);
        QVERIFY(inViewport(button, ui.root));
        // Its highlight hugs the label, which starts at the edge of the sidebar's rows.
        auto *brand = named(ui.root, "appBrandLabel");
        auto *navRow = named(ui.root, "navAll");
        QVERIFY(brand && navRow);
        const auto sceneRect = [&](QQuickItem *item) { return item->mapRectToItem(ui.root, item->boundingRect()); };
        QVERIFY(button->width() < brand->width() + 40);
        const bool rtl = ui.root->property("rightToLeft").toBool() || QGuiApplication::layoutDirection() == Qt::RightToLeft;
        const qreal gap = rtl ? sceneRect(navRow).right() - sceneRect(brand).right()
                              : sceneRect(brand).left() - sceneRect(navRow).left();
        QVERIFY2(qAbs(gap) <= 1, qPrintable(QString::number(gap))); // text widths aren't whole pixels
        QVERIFY(!named(ui.root, "preferencesButton"));
        auto *accessible = QAccessible::queryAccessibleInterface(button);
        QVERIFY(accessible);
        QCOMPARE(accessible->role(), QAccessible::Button);
        QVERIFY(!accessible->text(QAccessible::Name).isEmpty());
        const QString focusedKey = ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex());
        const QList<QPair<QString, QString>> actions = {
            {"appPreferences", "preferencesDialog"}, {"appShortcuts", "help"},
            {"appDiagnostics", "debugDialog"}, {"appAbout", "aboutDialog"}
        };
        const QList<QSize> sizes = isOffscreenPlatform() ? QList<QSize>{QSize(720, 540), QSize(1120, 740)}
                                                        : QList<QSize>{ui.window->size()};
        for (const auto size : sizes) {
            if (isOffscreenPlatform())
                ui.window->resize(size);
            QTRY_COMPARE(ui.root->width(), qreal(size.width()));
            settle(ui.window);
            // Enter the window only after popup layout, and click every action: closing alone
            // would also pass if a popup drawn outside the sidebar swallowed/fell through input.
            for (const auto &action : actions) {
                click(ui.window, button);
                QTRY_VERIFY(menu->property("opened").toBool());
                auto *entry = named(ui.root, "contextMenuItem_" + action.first);
                QVERIFY(entry && inViewport(entry, ui.root));
                click(ui.window, entry);
                auto *dialog = ui.window->findChild<QObject *>(action.second);
                QTRY_VERIFY(dialog && dialog->property("opened").toBool());
                QVERIFY(!menu->property("opened").toBool());
                QVERIFY(!ui.backend->viewerOpen());
                QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), focusedKey);
                if (action.first == "appAbout") {
                    auto *version = named(ui.root, "aboutVersionLabel");
                    QVERIFY(version);
                    QVERIFY(version->property("text").toString().contains(ui.backend->appVersion()));
                }
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY(!dialog->property("visible").toBool());
                QTRY_VERIFY(!button->hasActiveFocus()); // opened by mouse: no focus ring left behind
            }
        }
        button->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *first = named(ui.root, "contextMenuItem_appPreferences");
        QTRY_VERIFY(first && first->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Return);
        auto *help = ui.window->findChild<QObject *>("help");
        QTRY_VERIFY(help->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(button->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(menu->property("opened").toBool());
        if (demo) {
            // Screenshots use real CC0 media and wait for visible thumbnails, rather than
            // preserving an intermediate frame full of image-loading placeholders.
            ui.verifyTileRenderedColor(focusedKey, [](const QColor &) { return true; }, "sample photo loaded");
            auto *grid = named(ui.root, "gridList");
            QTRY_VERIFY(!findItem(grid, [&](QQuickItem *item) {
                return item->objectName() == "tileThumbnail" && inViewport(item, grid)
                    && item->property("status").toInt() != 1;
            }));
            QVERIFY(ui.snapshot("menu"));
        }
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(named(ui.root, "contextMenuItem_appQuit")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QTRY_VERIFY(button->hasActiveFocus());
        // So does Space held until it repeats.
        QTest::keyPress(ui.window, Qt::Key_Space);
        QKeyEvent repeat(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier, QStringLiteral(" "), true);
        QCoreApplication::sendEvent(ui.window, &repeat);
        QTest::keyRelease(ui.window, Qt::Key_Space);
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "contextMenuItem_appPreferences")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QTRY_VERIFY(button->hasActiveFocus());
        // A click on the button while it has the focus is still a mouse open (#813).
        click(ui.window, button);
        QTRY_VERIFY(menu->property("opened").toBool());
        settle(ui.window);
        QVERIFY(!named(ui.root, "contextMenuItem_appPreferences")->hasActiveFocus());
        click(ui.window, named(ui.root, "contextMenuItem_appPreferences"));
        auto *opened = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(opened->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!opened->property("visible").toBool());
        QTRY_VERIFY(!button->hasActiveFocus());
        button->forceActiveFocus(Qt::TabFocusReason);
        click(ui.window, button);
        QTRY_VERIFY(menu->property("opened").toBool());
        click(ui.window, button);
        QTRY_VERIFY(!menu->property("opened").toBool()); // A second brand click dismisses it.
        click(ui.window, button);
        QTRY_VERIFY(menu->property("opened").toBool());
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier,
                          QPoint(ui.window->width() - 8, ui.window->height() - 8));
        QTRY_VERIFY(!menu->property("opened").toBool());
        pressKey(ui.window, Qt::Key_S);
        QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *preferences = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(preferences->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!preferences->property("visible").toBool());
        QVERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #512: the Chitra menu's entries in order, each with its own icon, its keys as caps,
    // the version beside About, and texts lined up in either direction.
    void applicationMenuEntries_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        QTest::newRow("light-ar-rtl") << QString("ar") << true;
    }

    void applicationMenuEntries() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const bool rtl = language == "ar";
        UiHarness ui;
        QVERIFY(ui.init("app-menu-entries-" + language, language, light, seedMultiYearCatalog));
        if (isOffscreenPlatform()) {
            ui.window->resize(720, 480); // the smallest
            QTRY_COMPARE(ui.root->width(), 720.0);
        }
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        click(ui.window, named(ui.root, "applicationMenuButton"));
        QTRY_VERIFY(menu->property("opened").toBool());
        settle(ui.window);
        auto *content = named(menu->property("contentItem").value<QQuickItem *>(), "contextMenuColumn");
        QList<QQuickItem *> entries;
        for (QQuickItem *row : content->childItems()) {
            if (auto *entry = findItem(row, [](QQuickItem *i) {
                    return i->isVisible() && i->objectName().startsWith("contextMenuItem_");
                }))
                entries << entry;
        }
        std::sort(entries.begin(), entries.end(),
                  [&](QQuickItem *a, QQuickItem *b) { return sceneRect(a).top() < sceneRect(b).top(); });

        struct Entry { QString id; ushort glyph; QStringList keys; };
        const QList<Entry> expected = {
            {"appPreferences", 0xe017, {"Ctrl", ","}}, {"appShortcuts", 0xe018, {"?"}},
            {"appConnectAgents", 0xe019, {}}, {"appDiagnostics", 0xe01a, {"D"}},
            {"appAbout", 0xe00b, {}}, {"appQuit", 0xe01b, {"Q"}}};
        QCOMPARE(entries.size(), expected.size());
        QTRY_COMPARE(menu->property("opacity").toDouble(), 1.0); // grown into place
        const QImage frame = grabScene(ui.window);
        QList<QImage> icons;
        qreal textStart = -1;
        for (int i = 0; i < expected.size(); ++i) {
            const QString name = "contextMenuItem_" + expected[i].id;
            QQuickItem *entry = entries[i];
            QCOMPARE(entry->objectName(), name);
            QVERIFY2(sceneRect(content).contains(sceneRect(entry)), qPrintable(name));
            auto *glyph = named(entry, name + "Glyph");
            auto *label = named(entry, name + "Label");
            QVERIFY2(glyph && glyph->isVisible() && label, qPrintable(name));
            QCOMPARE(glyph->property("text").toString(), QString(QChar(expected[i].glyph)));
            // Drawn, from a glyph the font has: ink, and no two alike.
            const QImage icon = cropScene(frame, sceneRect(glyph).toAlignedRect());
            int ink = 0;
            for (int y = 0; y < icon.height(); ++y)
                for (int x = 0; x < icon.width(); ++x)
                    ink += std::abs(qGray(icon.pixel(x, y)) - qGray(icon.pixel(0, 0))) > 30;
            QVERIFY2(ink > 12, qPrintable(name));
            QVERIFY2(!icons.contains(icon), qPrintable(name));
            icons << icon;
            // The icon leads, and every text starts at one edge.
            const QRectF at = sceneRect(glyph), text = sceneRect(label);
            QVERIFY2(rtl ? at.left() >= text.right() : at.right() <= text.left(), qPrintable(name));
            const qreal start = rtl ? text.right() : text.left();
            if (textStart < 0)
                textStart = start;
            QVERIFY2(qAbs(start - textStart) <= 0.5, qPrintable(name));
            QVERIFY2(!label->property("truncated").toBool(), qPrintable(name));

            QStringList keys;
            qreal previous = -1;
            for (QQuickItem *cap : allNamed(entry, "keyCap")) {
                keys << cap->property("modelData").toString();
                const QRectF box = sceneRect(cap);
                QVERIFY2(sceneRect(entry).contains(box), qPrintable(name));
                QVERIFY2(rtl ? box.right() < text.left() : box.left() > text.right(), qPrintable(name));
                QVERIFY2(box.left() >= previous, qPrintable(name)); // a chord reads left to right
                previous = box.right();
            }
            QCOMPARE(keys, expected[i].keys);
            auto *accessible = QAccessible::queryAccessibleInterface(entry);
            QVERIFY(accessible);
            QCOMPARE(accessible->role(), QAccessible::MenuItem);
            QCOMPARE(accessible->text(QAccessible::Name), label->property("text").toString());
            QCOMPARE(accessible->text(QAccessible::Description),
                     expected[i].id == "appAbout" ? ui.backend->appVersion() : keys.join('+'));
        }
        QVERIFY(!ui.backend->appVersion().isEmpty());
        auto *version = named(ui.root, "contextMenuItem_appAboutTrailing");
        QVERIFY(version && version->isVisible());
        QCOMPARE(version->property("text").toString(), ui.backend->appVersion());
        QVERIFY(sceneRect(entries[4]).contains(sceneRect(version)));
        QVERIFY(ui.snapshot("entries"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #512: Quit in the menu, by mouse or keyboard, does what Q does.
    void applicationMenuQuit_data() {
        QTest::addColumn<QString>("route");
        QTest::newRow("q-key") << QString("q");
        QTest::newRow("menu-click") << QString("click");
        QTest::newRow("menu-keyboard") << QString("keyboard");
    }

    void applicationMenuQuit() {
        QFETCH(QString, route);
        UiHarness ui;
        QVERIFY(ui.init("app-menu-quit-" + route, "en", false, seedMultiYearCatalog));
        QSignalSpy quit(&ui.engine, &QQmlEngine::quit);
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        if (route == "q") {
            pressKey(ui.window, Qt::Key_Q);
        } else if (route == "click") {
            click(ui.window, button);
            QTRY_VERIFY(menu->property("opened").toBool());
            click(ui.window, named(ui.root, "contextMenuItem_appQuit"));
        } else {
            button->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(menu->property("opened").toBool());
            const QStringList ids = {"appPreferences", "appShortcuts", "appConnectAgents",
                                     "appDiagnostics", "appAbout", "appQuit"};
            const auto focused = [&](const QString &id) {
                auto *entry = named(ui.root, "contextMenuItem_" + id);
                return entry && entry->hasActiveFocus();
            };
            for (const QString &id : ids) { // down to Quit
                QTRY_VERIFY2(focused(id), qPrintable(id));
                if (id != ids.last())
                    pressKey(ui.window, Qt::Key_Down);
            }
            for (int i = ids.size() - 2; i >= 1; --i) { // and back up
                pressKey(ui.window, Qt::Key_Up);
                QTRY_VERIFY2(focused(ids[i]), qPrintable(ids[i]));
            }
            pressKey(ui.window, Qt::Key_Return); // on Keyboard Shortcuts
            auto *help = ui.window->findChild<QObject *>("help");
            QTRY_VERIFY(help->property("opened").toBool());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!help->property("visible").toBool());
            QTRY_VERIFY(button->hasActiveFocus());
            QCOMPARE(quit.count(), 0);
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(menu->property("opened").toBool());
            pressKey(ui.window, Qt::Key_End);
            QTRY_VERIFY(focused("appQuit"));
            pressKey(ui.window, Qt::Key_Return);
        }
        QTRY_COMPARE(quit.count(), 1);
        QVERIFY(!menu->property("opened").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #512: the photo and album menus have no icon column, their shortcuts are caps, and
    // every row fits, at the smallest window, mirrored in Arabic.
    void photoAndAlbumMenusDrawShortcutsAsCaps_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        QTest::newRow("light-ar-rtl") << QString("ar") << true;
    }

    void photoAndAlbumMenusDrawShortcutsAsCaps() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const bool rtl = language == "ar";
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("menu-caps-" + language, language, light, [](const QString &data, const QString &root) {
            return seedInfoCatalog(data, root)
                && execCatalog(data, "INSERT INTO albums (source_id, album_id, zone_name, kind, title)"
                                     " VALUES ('icloud', 'TRIP', 'PrimarySync', 'album', 'Trip');");
        }, script, true));
        QTRY_VERIFY(ui.backend->canUpload() && ui.backend->canAlbums());
        if (isOffscreenPlatform()) {
            ui.window->resize(720, 480);
            QTRY_COMPARE(ui.root->width(), 720.0);
        }
        const auto check = [&](const char *menuName, int chords) {
            auto *menu = ui.window->findChild<QObject *>(menuName);
            QTRY_VERIFY(menu && menu->property("opened").toBool());
            settle(ui.window);
            auto *content = named(menu->property("contentItem").value<QQuickItem *>(), "contextMenuColumn");
            QVERIFY(QRectF(0, 0, ui.root->width(), ui.root->height()).contains(sceneRect(content)));
            int rows = 0, seenChords = 0;
            for (QQuickItem *row : content->childItems()) {
                auto *entry = findItem(row, [](QQuickItem *i) {
                    return i->isVisible() && i->objectName().startsWith("contextMenuItem_");
                });
                if (!entry)
                    continue;
                ++rows;
                const QString name = entry->objectName();
                QVERIFY2(sceneRect(content).contains(sceneRect(entry)), qPrintable(name));
                auto *glyph = named(entry, name + "Glyph");
                auto *label = named(entry, name + "Label");
                QVERIFY2(glyph && !glyph->isVisible() && label, qPrintable(name));
                // The text starts where it did before there were icons: at the row's padding.
                const QRectF box = sceneRect(entry), text = sceneRect(label);
                QVERIFY2(qAbs(rtl ? box.right() - 10 - text.right() : text.left() - box.left() - 10) <= 0.5,
                         qPrintable(name));
                QVERIFY2(!label->property("truncated").toBool(), qPrintable(name));
                auto *accessible = QAccessible::queryAccessibleInterface(entry);
                QVERIFY(accessible);
                const auto caps = allNamed(entry, "keyCap");
                QStringList keys;
                for (int i = 0; i < caps.size(); ++i) {
                    keys << caps[i]->property("modelData").toString();
                    const QRectF cap = sceneRect(caps[i]);
                    QVERIFY2(box.contains(cap), qPrintable(name));
                    QVERIFY2(rtl ? cap.right() < text.left() : cap.left() > text.right(), qPrintable(name));
                    if (i > 0)
                        QVERIFY2(sceneRect(caps[i - 1]).right() < cap.left(), qPrintable(name));
                }
                QCOMPARE(keys.join('+'), accessible->text(QAccessible::Description));
                seenChords += keys.size() > 1;
                if (!caps.isEmpty()) // at the trailing edge
                    QVERIFY2(qAbs(rtl ? sceneRect(caps.first()).left() - box.left() - 10
                                      : box.right() - 10 - sceneRect(caps.last()).right()) <= 0.5,
                             qPrintable(name));
            }
            QVERIFY(rows >= 3);
            QCOMPARE(seenChords, chords);
            QVERIFY(ui.snapshot(menuName));
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!menu->property("opened").toBool());
        };
        QQuickItem *tile = nullptr;
        QTRY_VERIFY((tile = ui.visibleTile("icloud|info-1")) && tile->width() > 0);
        rightClick(ui.window, tile);
        check("contextMenu", 5); // Open with, Copy, Export, Import and Paste
        if (QTest::currentTestFailed())
            return;
        QQuickItem *album = nullptr;
        QTRY_VERIFY((album = named(ui.root, "userAlbum_0")) && album->isVisible());
        rightClick(ui.window, album);
        check("albumContextMenu", 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #464: the menu's Connect AI agents, by keyboard, with stand-ins for the agents.
    void applicationMenuConnectsAgents() {
        UiHarness ui;
        QVERIFY(ui.init("app-menu-connect-agents", "en", false, seedMultiYearCatalog));
        QTemporaryDir agents;
        QVERIFY(fixtures::fakeAgent(agents.path(), "claude") && fixtures::fakeAgent(agents.path(), "codex"));
        const QByteArray oldPath = qgetenv("PATH"), oldHome = qgetenv("HOME");
        const auto restore = qScopeGuard([&] {
            qputenv("PATH", oldPath);
            qputenv("HOME", oldHome);
        });
        qputenv("PATH", agents.filePath("bin").toUtf8()); // never the real agents
        qputenv("HOME", agents.path().toUtf8());
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        auto *toast = named(ui.root, "noticeToast");
        QVERIFY(button && menu && toast && !toast->isVisible());
        button->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "contextMenuItem_appPreferences")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Down); // past Keyboard Shortcuts
        auto *entry = named(ui.root, "contextMenuItem_appConnectAgents");
        QVERIFY(entry);
        QTRY_VERIFY(entry->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QTRY_VERIFY(button->hasActiveFocus()); // no dialog: focus comes straight back
        QTRY_VERIFY_WITH_TIMEOUT(toast->isVisible(), 60000);
        QVERIFY(findItem(toast, [](QQuickItem *item) {
            return item->property("text").toString()
                == "Chitra is connected to Claude Code and Codex. Start a new agent session to use it.";
        }));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Every mouse way of dismissing the menu: none may leave the button focused (its ring would
    // linger and the next click would count as a keyboard open) or take the keys from the grid.
    void applicationMenuMouseDismissalLeavesNoFocus() {
        UiHarness ui;
        // A Media Types row sits below the open menu, which covers the rows above it: the third
        // one, so that a menu a row taller or a wider font still leaves it clear.
        QVERIFY(ui.init("app-menu-mouse-dismiss", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaLive | chitra::MediaPortrait
                                                                 | chitra::MediaPanorama)
                                            + " WHERE asset_id IN ('2019-03-0', '2019-03-1');");
        }));
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QVERIFY(button && menu);
        ui.backend->setMediaTypesOpen(true); // a sidebar row to click below the menu
        const int last = ui.backend->totalCount() - 1;
        QVERIFY(last > 0);
        for (const char *route : {"button", "outside", "sidebar", "escape"}) {
            pressKey(ui.window, Qt::Key_Home);
            QTRY_COMPARE(ui.backend->focusedIndex(), 0);
            click(ui.window, button);
            QTRY_VERIFY(menu->property("opened").toBool());
            // A mouse open highlights no entry.
            QVERIFY2(!named(ui.root, "contextMenuItem_appPreferences")->hasActiveFocus(), route);
            if (qstrcmp(route, "button") == 0) {
                click(ui.window, button);
            } else if (qstrcmp(route, "outside") == 0) {
                QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier,
                                  QPoint(ui.window->width() - 8, ui.window->height() - 8));
            } else if (qstrcmp(route, "sidebar") == 0) {
                auto *row = named(ui.root, "mediaType_panoramas");
                QVERIFY(row && row->isVisible());
                QVERIFY(row->mapToScene(QPointF(0, 0)).y()
                        > button->mapToScene(QPointF(0, menu->property("y").toReal() + menu->property("height").toReal())).y());
                click(ui.window, row);
                QTRY_COMPARE(ui.backend->activeView(), row->property("view").toString());
                click(ui.window, named(ui.root, "navAll"));
                QTRY_COMPARE(ui.backend->activeView(), QString("all"));
                QTRY_COMPARE(ui.backend->totalCount(), last + 1); // the library is back before End
            } else {
                pressKey(ui.window, Qt::Key_Escape);
            }
            QTRY_VERIFY2(!menu->property("opened").toBool(), route);
            settle(ui.window);
            QVERIFY2(!button->hasActiveFocus(), route);
            QVERIFY2(!button->property("down").toBool(), route);
            pressKey(ui.window, Qt::Key_End);
            QTRY_VERIFY2(ui.backend->focusedIndex() == last, route);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void applicationMenuSurvivesSyncFailure() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "offline", "idle"));
        const QString executable = syncStatusSidecar(script.path());
        QVERIFY(!executable.isEmpty());
        UiHarness ui;
        QVERIFY(ui.init("app-menu-offline", "en", false, seedMultiYearCatalog, executable, true));
        QTRY_COMPARE(ui.backend->authState(), QString("offline"));
        const int count = ui.backend->totalCount();
        const QString key = ui.backend->rowModel()->compositeKeyAt(0);
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QVERIFY(button && menu);
        for (const QString &auth : {QString("offline"), QString("session_expired"), QString("authenticated")}) {
            QVERIFY(syncStatusState(script.path(), auth, "idle"));
            ui.backend->retryAuth();
            QTRY_COMPARE(ui.backend->authState(), auth);
            click(ui.window, button);
            QTRY_VERIFY(menu->property("opened").toBool());
            click(ui.window, named(ui.root, "contextMenuItem_appPreferences"));
            auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
            QTRY_VERIFY(dialog && dialog->property("opened").toBool());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!dialog->property("visible").toBool());
            QTRY_VERIFY(!button->hasActiveFocus());
            QCOMPARE(ui.backend->totalCount(), count);
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(0), key);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void applicationMenuDownOverridesWindowNavigation() {
        UiHarness ui;
        QVERIFY(ui.init("app-menu-down", "en", false, seedMultiYearCatalog));
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QVERIFY(button && menu);
        for (const bool places : {false, true}) {
            if (places) {
                pressKey(ui.window, Qt::Key_P);
                QTRY_COMPARE(ui.backend->activeView(), QString("map"));
            }
            const QString key = ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex());
            button->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Down);
            QTRY_VERIFY(menu->property("opened").toBool());
            QTRY_VERIFY(named(ui.root, "contextMenuItem_appPreferences")->hasActiveFocus());
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), key);
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!menu->property("opened").toBool());
            QTRY_VERIFY(button->hasActiveFocus());
        }
        QVERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void aboutContentSurvivesTransitions() {
        UiHarness ui;
        QVERIFY(ui.init("about-transitions", "en", false, seedMultiYearCatalog));
        auto *about = ui.window->findChild<QObject *>("aboutDialog");
        QVERIFY(about);
        auto *loader = about->property("contentItem").value<QQuickItem *>();
        QVERIFY(loader);
        QVERIFY(!loader->property("active").toBool());
        // Hold both phases so content/geometry assertions depend on lifecycle, not on
        // how fast the host happens to execute the Material animations.
        QQmlComponent held(&ui.engine);
        held.setData("import QtQuick\nTransition { PauseAnimation { duration: 60000 } }", QUrl());
        for (const char *phase : {"enter", "exit"}) {
            QObject *transition = held.create();
            QVERIFY2(transition, qPrintable(held.errorString()));
            transition->setParent(about);
            QVERIFY(about->setProperty(phase, QVariant::fromValue(transition)));
        }
        click(ui.window, named(ui.root, "applicationMenuButton"));
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QTRY_VERIFY(menu && menu->property("opened").toBool());
        click(ui.window, named(ui.root, "contextMenuItem_appAbout"));
        QTRY_VERIFY(about->property("visible").toBool());
        QVERIFY(!about->property("opened").toBool());
        QVERIFY(loader->property("active").toBool());
        auto *version = named(ui.root, "aboutVersionLabel");
        QVERIFY(version);
        settle(ui.window);
        const qreal height = about->property("height").toReal();
        QVERIFY(height > 100);
        const QRect area = version->mapRectToScene(version->boundingRect()).toAlignedRect();
        const QImage opening = cropScene(grabScene(ui.window), area);
        QVERIFY(!opening.isNull());
        const QColor background = opening.pixelColor(opening.width() - 1, opening.height() - 1);
        int ink = 0;
        for (int y = 0; y < opening.height(); ++y)
            for (int x = 0; x < opening.width(); ++x) {
                const QColor pixel = opening.pixelColor(x, y);
                ink += std::abs(pixel.red() - background.red()) + std::abs(pixel.green() - background.green())
                           + std::abs(pixel.blue() - background.blue()) > 45;
            }
        QVERIFY2(ink > 10, "About text must render while its enter transition is held");
        QSignalSpy hiding(about, SIGNAL(aboutToHide()));
        click(ui.window, named(ui.root, "aboutCloseButton"));
        QTRY_COMPARE(hiding.count(), 1);
        QVERIFY(about->property("visible").toBool());
        QVERIFY(!about->property("opened").toBool());
        QVERIFY(loader->property("active").toBool());
        QCOMPARE(about->property("height").toReal(), height);
        settle(ui.window);
        QCOMPARE(cropScene(grabScene(ui.window), area), opening);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void applicationMenuReleasesHiddenHeaderFocus() {
        UiHarness ui;
        QVERIFY(ui.init("app-menu-hidden-focus", "en", false, seedMultiYearCatalog));
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QVERIFY(button && menu);
        const QString assetId = ui.backend->rowModel()->assetAt(ui.backend->focusedIndex()).value("assetId").toString();
        for (int route = 0; route < 3; ++route) {
            auto *focusedControl = route == 2 ? named(ui.root, "navRecent") : button;
            QVERIFY(focusedControl);
            focusedControl->forceActiveFocus(Qt::TabFocusReason);
            if (route != 2) {
                pressKey(ui.window, Qt::Key_Return);
                QTRY_VERIFY(menu->property("opened").toBool());
            }
            if (route == 1) {
                click(ui.window, named(ui.root, "contextMenuItem_appPreferences"));
                auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
                QTRY_VERIFY(dialog && dialog->property("opened").toBool());
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY(!dialog->property("visible").toBool());
            } else if (route == 0) {
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY(!menu->property("opened").toBool());
            }
            QTRY_VERIFY(focusedControl->hasActiveFocus());
            pressKey(ui.window, Qt::Key_S);
            QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
            QVERIFY2(!focusedControl->hasActiveFocus(), "hiding the sidebar must release its controls' focus");
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(ui.backend->viewerOpen());
            QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), assetId);
            QVERIFY(!menu->property("opened").toBool());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!ui.backend->viewerOpen());
            pressKey(ui.window, Qt::Key_S);
            QTRY_VERIFY(named(ui.root, "sidebar")->isVisible());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Every setting has its row, as on a computer that can check photos.
    static bool seedWithEverySetting(const QString &dataDir, const QString &rootDir) {
        QSettings(QDir(dataDir).filePath("settings.ini"), QSettings::IniFormat).setValue("search/check_compatible", true);
        return seedMultiYearCatalog(dataDir, rootDir);
    }

    void preferencesSheet_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        QTest::newRow("light-ar-rtl") << QString("ar") << true;
    }

    void preferencesSheet() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const bool rtl = language == "ar";
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedWithEverySetting));
        const QString configPath = ui.dir.filePath("config/chitra/config.toml");
        const auto saved = [&] { QFile f(configPath); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
        const auto settingValue = [&](const QString &id) {
            for (const QVariant &entry : ui.backend->settings())
                if (entry.toMap().value("id") == id)
                    return entry.toMap().value("value");
            return QVariant();
        };

        // Nothing of the sheet exists until it is first opened.
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        auto *loader = dialog ? dialog->findChild<QQuickItem *>("preferencesLoader") : nullptr;
        QVERIFY(dialog && loader);
        QVERIFY(!loader->property("item").value<QObject *>());
        QVERIFY(!named(ui.root, "preferencesSheet"));

        // Ctrl+, opens it with the sections focused, on Library.
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *sheet = named(ui.root, "preferencesSheet");
        auto *sections = named(ui.root, "preferencesSections");
        QVERIFY(sheet && sections);
        QTRY_VERIFY(sections->hasActiveFocus());
        QCOMPARE(sheet->property("sectionIndex").toInt(), 0);
        // RTL puts the sections column on the right, beside the settings.
        settle(ui.window);
        auto *settings = named(ui.root, "preferencesSettings");
        QCOMPARE(sections->mapToScene(QPointF()).x() > settings->mapToScene(QPointF()).x(), rtl);

        // Every setting in the schema is on the one page, under its heading, in this order.
        const QList<std::pair<QString, QStringList>> page = {
            {"library", {"cache.limit_gb", "cache.prepare_previews", "icloud.writes", "icloud.work_after_close"}},
            {"viewing", {"grid.default_view", "viewer.videos_start_muted", "slideshow.interval_s"}},
            {"search", {"search.index", "search.check"}},
            {"diagnostics", {"diagnostics.record"}},
        };
        QStringList shown;
        qreal below = -1;
        for (const auto &[section, ids] : page) {
            auto *heading = named(ui.root, "preferencesHeading_" + section);
            QVERIFY2(heading && heading->isVisible(), qPrintable(section));
            QVERIFY2(heading->mapToItem(settings, QPointF()).y() > below, qPrintable(section));
            below = heading->mapToItem(settings, QPointF()).y();
            auto *headingIface = QAccessible::queryAccessibleInterface(heading);
            QVERIFY(headingIface);
            QCOMPARE(headingIface->role(), QAccessible::Heading);
            for (const QString &id : ids) {
                auto *row = named(ui.root, "setting_" + id);
                QVERIFY2(row && row->isVisible(), qPrintable(id));
                QVERIFY2(row->mapToItem(settings, QPointF()).y() > below, qPrintable(id));
                below = row->mapToItem(settings, QPointF()).y();
                shown << id;
            }
        }
        shown.sort();
        QStringList schemaIds;
        for (const auto &setting : chitra::config::schema())
            schemaIds << setting.id;
        schemaIds.sort();
        QCOMPARE(shown, schemaIds);
        QVERIFY(ui.snapshot("preferences-default"));

        // Slideshow (F1.18): the interval, 5 s by default, applies at once and saves.
        auto *interval = named(ui.root, "settingNumber_slideshow.interval_s");
        QVERIFY(interval && interval->isVisible());
        QVERIFY(!named(ui.root, "settingRestartNote_slideshow.interval_s")->isVisible());
        QCOMPARE(interval->property("value").toInt(), 5);
        QCOMPARE(ui.backend->slideshowIntervalMs(), 5000);
        QVERIFY(interval->setProperty("value", 8));
        QMetaObject::invokeMethod(interval, "valueModified");
        QTRY_COMPARE(ui.backend->slideshowIntervalMs(), 8000);
        QTRY_VERIFY(saved().contains("[slideshow]\ninterval_s = 8"));

        // Down moves to Viewing; the arrow toward the settings enters it.
        pressKey(ui.window, Qt::Key_Down);
        QTRY_COMPARE(sheet->property("sectionIndex").toInt(), 1);
        pressKey(ui.window, rtl ? Qt::Key_Left : Qt::Key_Right);
        QTRY_VERIFY(named(ui.root, "settingChoice_grid.default_view_days")->hasActiveFocus());
        QVERIFY(ui.snapshot("preferences-viewing"));
        // Up and in again, then Tab to the iCloud switch (the number is off while Auto is on).
        sections->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Up);
        QTRY_COMPARE(sheet->property("sectionIndex").toInt(), 0);
        pressKey(ui.window, Qt::Key_Tab);
        QTRY_VERIFY(named(ui.root, "settingAuto_cache.limit_gb")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Tab);
        QTRY_VERIFY(named(ui.root, "settingToggle_cache.prepare_previews")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Tab);
        auto *writes = named(ui.root, "settingToggle_icloud.writes");
        QTRY_VERIFY(writes->hasActiveFocus());
        QVERIFY(named(ui.root, "settingRestartNote_icloud.writes")->isVisible());
        // Space turns it off and saves it; again turns it on, which is the default, so the
        // line goes. The bare shortcuts stay off while the sheet is open (S would hide the sidebar).
        QVERIFY(writes->property("on").toBool());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(saved().contains("[icloud]\nwrites = false"));
        QCOMPARE(settingValue("icloud.writes"), QVariant(false));
        QVERIFY(!writes->property("on").toBool());
        pressChar(ui.window, 'S');
        QVERIFY(named(ui.root, "sidebar")->isVisible());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(!saved().contains("writes"));
        QCOMPARE(settingValue("icloud.writes"), QVariant(true));
        QVERIFY(writes->hasActiveFocus()); // a change keeps the row and its focus

        // Library, by mouse: prepare_previews applies at the next start and says so; the
        // cache limit applies at once.
        // A screen reader's press action selects a section, like a click.
        auto *list = QAccessible::queryAccessibleInterface(sections);
        QVERIFY(list);
        QCOMPARE(list->role(), QAccessible::List);
        auto *viewingEntry = named(ui.root, "preferencesSection_viewing");
        auto *viewingIface = QAccessible::queryAccessibleInterface(viewingEntry);
        QVERIFY(viewingIface && viewingIface->actionInterface());
        QCOMPARE(viewingIface->role(), QAccessible::ListItem);
        QVERIFY(!viewingIface->state().selected);
        viewingIface->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
        QTRY_COMPARE(sheet->property("sectionIndex").toInt(), 1);
        QVERIFY(viewingIface->state().selected);
        QVERIFY(sections->hasActiveFocus());
        click(ui.window, named(ui.root, "preferencesSection_library"));
        QTRY_COMPARE(sheet->property("sectionIndex").toInt(), 0);
        QVERIFY(named(ui.root, "settingRestartNote_cache.prepare_previews")->isVisible());
        QVERIFY(!named(ui.root, "settingRestartNote_cache.limit_gb")->isVisible());
        click(ui.window, named(ui.root, "settingToggle_cache.prepare_previews"));
        QTRY_VERIFY(saved().contains("prepare_previews = false"));

        // Cache limit (moved here from Diagnostics): Auto by default; turning Auto off fixes
        // it at the limit in force (no eviction from the click itself), the spin box then
        // sets it, an edit on disk shows, and Auto comes back.
        auto *autoBox = named(ui.root, "settingAuto_cache.limit_gb");
        auto *spinBox = named(ui.root, "settingNumber_cache.limit_gb");
        QVERIFY(autoBox && spinBox);
        QCOMPARE(ui.backend->cacheLimitGb(), 0);
        QTRY_VERIFY(ui.backend->cacheLimitInForceGb() > 0);
        QVERIFY(autoBox->property("on").toBool());
        QVERIFY(!spinBox->property("enabled").toBool());
        QVERIFY(named(ui.root, "settingAutoHint_cache.limit_gb")->isVisible());
        const int inForce = qMax(1, qRound(ui.backend->cacheLimitInForceGb()));
        click(ui.window, autoBox);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), inForce);
        QTRY_VERIFY(spinBox->property("enabled").toBool());
        QCOMPARE(spinBox->property("value").toInt(), inForce);
        const int target = inForce == 8 ? 10 : 8;
        QVERIFY(spinBox->setProperty("value", target));
        QMetaObject::invokeMethod(spinBox, "valueModified");
        QTRY_COMPARE(ui.backend->cacheLimitGb(), target);
        QTRY_VERIFY(saved().contains("limit_gb = " + QByteArray::number(target)));
        // By keyboard: Tab from Auto into the number, type a new one, Return commits it.
        const int typed = 17;
        autoBox->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Tab);
        QTRY_VERIFY(spinBox->hasActiveFocus());
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        for (const QChar digit : QString::number(typed))
            pressChar(ui.window, char(digit.unicode()));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), typed);
        QTRY_VERIFY(saved().contains("limit_gb = " + QByteArray::number(typed)));
        QVERIFY(spinBox->hasActiveFocus());
        QVERIFY(dialog->property("opened").toBool()); // Return didn't close the sheet
        const int edited = qMax(inForce, typed) + 5; // unlike the app's own value and Auto's
        {
            QFile config(configPath);
            QVERIFY(config.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(config.write("[cache]\nlimit_gb = " + QByteArray::number(edited) + "\n") > 0);
        }
        QTRY_COMPARE(ui.backend->cacheLimitGb(), edited);
        QTRY_COMPARE(spinBox->property("value").toInt(), edited);
        QTRY_VERIFY(named(ui.root, "settingToggle_cache.prepare_previews")->property("on").toBool()); // the edit dropped it
        // limit_gb = 0 is Auto too: the sheet shows it so, and turning Auto off still works.
        {
            QFile config(configPath);
            QVERIFY(config.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(config.write("[cache]\nlimit_gb = 0\n") > 0);
        }
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 0);
        QTRY_VERIFY(autoBox->property("on").toBool());
        QVERIFY(!spinBox->property("enabled").toBool());
        // The disabled box shows Auto's limit once it is worked out, not the old fixed one.
        QTRY_VERIFY(qAbs(ui.backend->cacheLimitInForceGb() - edited) > 1);
        QTRY_COMPARE(spinBox->property("value").toInt(), qMax(1, qRound(ui.backend->cacheLimitInForceGb())));
        click(ui.window, autoBox);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), inForce);
        QTRY_VERIFY(!autoBox->property("on").toBool());
        click(ui.window, autoBox);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 0);

        // Ctrl+, closes it and the grid has the keys again; the app menu reopens it, Esc closes it.
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        pressKey(ui.window, Qt::Key_End);
        QTRY_COMPARE(ui.backend->focusedIndex(), ui.backend->totalCount() - 1);
        click(ui.window, named(ui.root, "applicationMenuButton"));
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QTRY_VERIFY(menu && menu->property("opened").toBool());
        click(ui.window, named(ui.root, "contextMenuItem_appPreferences"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(named(ui.root, "preferencesSheet"), sheet); // loaded once
        QTRY_VERIFY(sections->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        // Opened with the mouse: no focus ring may linger on the menu button afterwards.
        QVERIFY(!named(ui.root, "applicationMenuButton")->property("activeFocus").toBool());
        // Ctrl+, opens it again after any way of closing it (the sheet's own Ctrl+, must not
        // stay armed while hidden, or it makes the sequence ambiguous with the opener's).
        for (int route = 0; route < 3; ++route) {
            pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
            QTRY_VERIFY2(dialog->property("opened").toBool(), qPrintable(QString::number(route)));
            if (route == 0)
                pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
            else if (route == 1)
                pressKey(ui.window, Qt::Key_Escape);
            else
                click(ui.window, named(ui.root, "preferencesCloseButton"));
            QTRY_VERIFY2(!dialog->property("visible").toBool(), qPrintable(QString::number(route)));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q51: one scrolling page; the list jumps to a heading, follows the user's scrolling and
    // the keyboard's focus, and keeps a chosen entry the page can't bring to the top.
    void preferencesJumpList_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<bool>("everySetting");
        QTest::newRow("dark-en") << QString("en") << false << true;
        QTest::newRow("light-ar-rtl") << QString("ar") << true << true;
        QTest::newRow("dark-en-no-gpu") << QString("en") << false << false;
    }

    void preferencesJumpList() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(bool, everySetting);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, everySetting ? seedWithEverySetting : seedMultiYearCatalog));
        useDefaultWindowSize(ui.window);

        // Opened at a section before the sheet was ever loaded, as the search notice does.
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QVERIFY(dialog && QMetaObject::invokeMethod(dialog, "openSection", Q_ARG(QVariant, QStringLiteral("search"))));
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle(ui.window);
        auto *sheet = named(ui.root, "preferencesSheet");
        auto *sections = named(ui.root, "preferencesSections");
        auto *page = named(ui.root, "preferencesSettings");
        QVERIFY(sheet && sections && page);
        const auto marked = [&] { return sheet->property("sectionIndex").toInt(); };
        const auto offset = [&] { return page->property("contentY").toReal(); };
        const auto maximum = [&] { return page->property("contentHeight").toReal() - page->height(); };
        const auto headingY = [&](const char *id) {
            auto *heading = named(ui.root, QString("preferencesHeading_") + id);
            return heading->mapToItem(page, QPointF()).y() + offset();
        };
        const auto control = [&](const char *name) { return named(ui.root, name); };
        QVERIFY(maximum() > 0);
        QTRY_COMPARE(marked(), 2);
        QTRY_VERIFY(inViewport(control("preferencesHeading_search"), page));
        QVERIFY(inViewport(control("settingChoice_search.index_auto"), page));

        // Search, near the end, can't reach the top: it stays marked though Viewing is there.
        QTRY_COMPARE(offset(), maximum());
        QVERIFY(headingY("search") - offset() > 40);

        // A click brings a heading to the top.
        click(ui.window, control("preferencesSection_library"));
        QTRY_COMPARE(offset(), headingY("library"));
        QCOMPARE(marked(), 0);
        click(ui.window, control("preferencesSection_viewing"));
        QTRY_COMPARE(offset(), headingY("viewing"));
        QCOMPARE(marked(), 1);
        click(ui.window, control("preferencesSection_search"));
        QTRY_COMPARE(offset(), maximum());
        QCOMPARE(marked(), 2);
        // Using a setting with the mouse neither moves the page nor the mark.
        // One of Viewing's, so the mark would have somewhere else to go.
        auto *interval = control("settingNumber_slideshow.interval_s");
        QVERIFY(inViewport(interval, page));
        auto *more = interval->property("up").value<QObject *>()->property("indicator").value<QQuickItem *>();
        {
            const AtSpeed atSpeed; // held that long, Qt's stepper begins to repeat instead
            click(ui.window, more);
        }
        QTRY_COMPARE(ui.backend->slideshowIntervalMs(), 6000);
        settle(ui.window);
        QCOMPARE(offset(), maximum());
        QCOMPARE(marked(), 2);
        QVERIFY(ui.snapshot("preferences-end"));

        // The list follows the wheel, to the top and to the end.
        const auto spin = [&](int delta) {
            for (int i = 0; i < 12; ++i)
                wheel(ui.window, page, delta);
        };
        spin(120);
        QTRY_COMPARE(offset(), 0.0);
        QTRY_COMPARE(marked(), 0);
        spin(-120);
        QTRY_COMPARE(offset(), maximum());
        QTRY_COMPARE(marked(), 3);
        spin(120);
        QTRY_COMPARE(marked(), 0);
        QTRY_COMPARE(offset(), 0.0);

        // And the scroll bar, dragged until Viewing is at the top: after a jump too. In a lower window, or
        // with short texts the page ends there, and then it marks Search.
        const QSize usual = ui.window->size();
        ui.window->resize(usual - QSize(0, 200));
        QTRY_COMPARE(ui.root->height(), usual.height() - 200.0);
        QTRY_VERIFY(maximum() > headingY("viewing") + 60);
        settle(ui.window);
        click(ui.window, control("preferencesSection_library"));
        QTRY_COMPARE(marked(), 0);
        auto *bar = control("preferencesScrollBar");
        QVERIFY(bar && bar->isVisible());
        const qreal travel = (headingY("viewing") + 4) * bar->height() / page->property("contentHeight").toReal();
        const QPoint from = bar->mapToScene(QPointF(bar->width() / 2, 20)).toPoint();
        const QPoint to = from + QPoint(0, qCeil(travel));
        QTest::mouseMove(ui.window, from);
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, from);
        QTest::mouseMove(ui.window, to);
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, to);
        QTRY_VERIFY(qAbs(offset() - headingY("viewing")) < 12);
        QCOMPARE(marked(), 1);
        ui.window->resize(usual);
        QTRY_COMPARE(ui.root->height(), qreal(usual.height()));
        settle(ui.window);

        // Up and Down in the list move the mark and the page.
        click(ui.window, control("preferencesSection_library"));
        QVERIFY(sections->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down);
        QTRY_COMPARE(offset(), headingY("viewing"));
        QCOMPARE(marked(), 1);
        pressKey(ui.window, Qt::Key_Down);
        QTRY_COMPARE(offset(), maximum());
        QCOMPARE(marked(), 2);
        pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(marked(), 3);
        pressKey(ui.window, Qt::Key_Down); // the end: stays
        QCOMPARE(marked(), 3);
        pressKey(ui.window, Qt::Key_Up);
        pressKey(ui.window, Qt::Key_Up);
        pressKey(ui.window, Qt::Key_Up);
        QTRY_COMPARE(offset(), headingY("library"));
        QCOMPARE(marked(), 0);

        // Tab from one section's last setting into the next marks it and brings it into view.
        auto *last = control("settingToggle_icloud.work_after_close");
        last->forceActiveFocus(Qt::TabFocusReason);
        QCOMPARE(marked(), 0);
        pressKey(ui.window, Qt::Key_Tab);
        auto *years = control("settingChoice_grid.default_view_years");
        QTRY_VERIFY(years->hasActiveFocus());
        QCOMPARE(marked(), 1);
        QVERIFY(inViewport(years, page));
        auto *search = control("settingChoice_search.index_auto");
        for (int i = 0; i < 20 && !search->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(search->hasActiveFocus());
        QCOMPARE(marked(), 2);
        QVERIFY(inViewport(search, page));
        auto *record = control("settingToggle_diagnostics.record");
        auto *check = control("settingToggle_search.check");
        QCOMPARE(check->isVisible(), everySetting);
        bool checkHadFocus = false;
        for (int i = 0; i < 20 && !record->hasActiveFocus(); ++i) {
            pressKey(ui.window, Qt::Key_Tab);
            checkHadFocus |= check->hasActiveFocus();
        }
        QCOMPARE(checkHadFocus, everySetting);
        QVERIFY(record->hasActiveFocus());
        QCOMPARE(marked(), 3);
        // With the page at its end and another section marked from the keyboard, a wheel turn that
        // can't move the page still hands the mark back to what the page shows.
        QCOMPARE(offset(), maximum());
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_COMPARE(marked(), 2);
        QCOMPARE(offset(), maximum());
        wheel(ui.window, page, -120);
        QTRY_COMPARE(marked(), 3);
        // And back up with Shift+Tab: a section's first setting brings its heading along.
        auto *autoBox = control("settingAuto_cache.limit_gb");
        for (int i = 0; i < 20 && !autoBox->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QVERIFY(autoBox->hasActiveFocus());
        QCOMPARE(marked(), 0);
        QTRY_VERIFY(inViewport(control("preferencesHeading_library"), page));

        // The smallest window: a chosen heading stays in place through the new layout.
        click(ui.window, control("preferencesSection_viewing"));
        ui.window->resize(720, 480);
        QTRY_COMPARE(ui.window->contentItem()->size(), QSizeF(720, 480));
        QTRY_COMPARE(offset(), headingY("viewing"));
        QCOMPARE(marked(), 1);
        QVERIFY(ui.snapshot("preferences-smallest"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q51: a changed setting offers an arrow beside its title that puts the default back.
    void preferencesResetArrow_data() {
        preferencesSheet_data();
    }

    void preferencesResetArrow() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const bool rtl = language == "ar";
        const QByteArray savedEnv = qgetenv("CHITRA_VIDEOS_START_MUTED");
        qunsetenv("CHITRA_VIDEOS_START_MUTED");
        const auto restoreEnv = qScopeGuard([&] {
            if (!savedEnv.isNull())
                qputenv("CHITRA_VIDEOS_START_MUTED", savedEnv);
        });
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        click(ui.window, named(ui.root, "preferencesSection_viewing"));
        settle(ui.window);
        auto *row = named(ui.root, "setting_viewer.videos_start_muted");
        auto *toggle = named(ui.root, "settingToggle_viewer.videos_start_muted");
        auto *arrow = named(ui.root, "settingReset_viewer.videos_start_muted");
        QVERIFY(row && toggle && arrow);
        const QString title = QCoreApplication::translate("PreferencesSheet", "Start videos muted");
        auto *label = findItem(row, [&](QQuickItem *item) { return item->property("text").toString() == title; });
        QVERIFY(label);
        QVERIFY(!arrow->isVisible());
        const QPointF place = toggle->mapToScene({});

        click(ui.window, toggle);
        QTRY_VERIFY(toggle->property("on").toBool());
        QTRY_VERIFY(arrow->isVisible());
        settle(ui.window);
        QCOMPARE(toggle->mapToScene({}), place);
        // Right after the title, before the control; mirrored in RTL.
        const QRectF titleRect = label->mapRectToScene(label->boundingRect());
        const QRectF arrowRect = arrow->mapRectToScene(arrow->boundingRect());
        const qreal gap = rtl ? titleRect.left() - arrowRect.right() : arrowRect.left() - titleRect.right();
        QVERIFY2(gap >= 0 && gap <= 8, qPrintable(QString::number(gap)));
        QCOMPARE(arrowRect.center().x() < toggle->mapToScene({}).x(), !rtl);
        QVERIFY(ui.snapshot("preferences-arrow"));

        click(ui.window, arrow);
        QTRY_VERIFY(!toggle->property("on").toBool());
        QTRY_VERIFY(!arrow->isVisible());
        for (const auto key : {Qt::Key_Return, Qt::Key_Space}) {
            click(ui.window, toggle);
            QTRY_VERIFY(arrow->isVisible());
            arrow->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, key);
            QTRY_VERIFY(!toggle->property("on").toBool());
            QTRY_VERIFY(!arrow->isVisible());
            QVERIFY(toggle->hasActiveFocus());
        }
        QVERIFY(dialog->property("opened").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #283: a choice setting is a group of options: the one in force is marked, Left and Right
    // (mirrored in RTL) move the choice and the focus, Reset puts the default back, and the
    // environment locks it.
    void preferencesChoiceSetting_data() {
        preferencesSheet_data();
    }

    void preferencesChoiceSetting() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const bool rtl = language == "ar";
        const QByteArray savedEnv = qgetenv("CHITRA_SEARCH_INDEX");
        qunsetenv("CHITRA_SEARCH_INDEX");
        const auto restoreEnv = qScopeGuard([&] {
            if (!savedEnv.isNull())
                qputenv("CHITRA_SEARCH_INDEX", savedEnv);
        });
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        const QString configPath = ui.dir.filePath("config/chitra/config.toml");
        const auto saved = [&] { QFile f(configPath); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
        const auto mode = [&] {
            for (const QVariant &entry : ui.backend->settings())
                if (entry.toMap().value("id") == "search.index")
                    return entry.toMap().value("value").toString();
            return QString();
        };

        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        auto *sheet = named(ui.root, "preferencesSheet");
        QVERIFY(sheet);
        click(ui.window, named(ui.root, "preferencesSection_search"));
        settle(ui.window);
        auto *autoOption = named(ui.root, "settingChoice_search.index_auto");
        auto *localOption = named(ui.root, "settingChoice_search.index_local");
        auto *manualOption = named(ui.root, "settingChoice_search.index_manual");
        auto *reset = named(ui.root, "settingReset_search.index");
        QVERIFY(autoOption && localOption && manualOption && reset);
        auto *page = named(ui.root, "preferencesSettings");
        QVERIFY(inViewport(autoOption, page) && inViewport(localOption, page) && inViewport(manualOption, page));
        QVERIFY(autoOption->property("chosen").toBool());
        QVERIFY(!reset->isVisible());
        QVERIFY(!named(ui.root, "settingRestartNote_search.index")->isVisible()); // applies at once
        // Reading order: Automatic first, mirrored in RTL.
        QCOMPARE(autoOption->mapToScene(QPointF()).x() < localOption->mapToScene(QPointF()).x(), !rtl);
        QCOMPARE(localOption->mapToScene(QPointF()).x() < manualOption->mapToScene(QPointF()).x(), !rtl);
        auto *iface = QAccessible::queryAccessibleInterface(localOption);
        QVERIFY(iface);
        QCOMPARE(iface->role(), QAccessible::RadioButton);
        QCOMPARE(iface->text(QAccessible::Name), QCoreApplication::translate("PreferencesSheet", "Downloaded photos only"));
        QVERIFY(ui.snapshot("preferences-choice"));

        // Keyboard: the arrow toward the end of the row chooses the next option and takes the focus.
        autoOption->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, rtl ? Qt::Key_Left : Qt::Key_Right);
        QTRY_COMPARE(mode(), QString("local"));
        QTRY_VERIFY(localOption->hasActiveFocus());
        QTRY_COMPARE(saved(), QByteArray("[search]\nindex = \"local\"\n"));
        QVERIFY(localOption->property("chosen").toBool() && !autoOption->property("chosen").toBool());
        QTRY_VERIFY(reset->isVisible());
        pressKey(ui.window, rtl ? Qt::Key_Left : Qt::Key_Right);
        QTRY_COMPARE(mode(), QString("manual"));
        pressKey(ui.window, rtl ? Qt::Key_Left : Qt::Key_Right); // the end: stays
        QCOMPARE(mode(), QString("manual"));
        QVERIFY(manualOption->hasActiveFocus());

        // Mouse on an option, then Reset puts the default back, removes the line and keeps the focus on the group.
        click(ui.window, localOption);
        QTRY_COMPARE(mode(), QString("local"));
        click(ui.window, reset);
        QTRY_COMPARE(mode(), QString("auto"));
        QTRY_VERIFY(!saved().contains("index"));
        QTRY_VERIFY(autoOption->hasActiveFocus());
        QVERIFY(!reset->isVisible());

        // An edit in config.toml shows too (it is live).
        {
            QFile config(configPath);
            QVERIFY(config.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(config.write("[search]\nindex = \"manual\"\n") > 0);
        }
        QTRY_VERIFY(manualOption->property("chosen").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void preferencesChoiceLockedByEnvironment() {
        const QByteArray savedEnv = qgetenv("CHITRA_SEARCH_INDEX");
        qputenv("CHITRA_SEARCH_INDEX", "local");
        const auto restoreEnv = qScopeGuard([&] {
            if (savedEnv.isNull())
                qunsetenv("CHITRA_SEARCH_INDEX");
            else
                qputenv("CHITRA_SEARCH_INDEX", savedEnv);
        });
        UiHarness ui;
        QVERIFY(ui.init("preferences-choice-locked", "en", false, seedMultiYearCatalog));
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        auto *sheet = named(ui.root, "preferencesSheet");
        QVERIFY(sheet);
        click(ui.window, named(ui.root, "preferencesSection_search"));
        settle(ui.window);
        auto *localOption = named(ui.root, "settingChoice_search.index_local");
        auto *manualOption = named(ui.root, "settingChoice_search.index_manual");
        QVERIFY(localOption && manualOption);
        QVERIFY(localOption->property("chosen").toBool()); // the environment's value
        QVERIFY(!manualOption->isEnabled());
        QVERIFY(named(ui.root, "settingLockedNote_search.index")->isVisible());
        QVERIFY(!named(ui.root, "settingReset_search.index")->isVisible());
        click(ui.window, manualOption);
        QVERIFY(localOption->property("chosen").toBool()); // a click changes nothing
    }

    // #282: the grid view setting in Preferences: a choice that applies at the next start (the
    // open view stays), resets to Days, and is locked by CHITRA_GRID_VIEW.
    void preferencesGridDefaultView_data() {
        QTest::addColumn<bool>("light");
        QTest::addColumn<bool>("locked");
        QTest::newRow("dark") << false << false;
        QTest::newRow("light") << true << false;
        QTest::newRow("locked") << false << true;
    }
    void preferencesGridDefaultView() {
        QFETCH(bool, light);
        QFETCH(bool, locked);
        const QByteArray savedEnv = qgetenv("CHITRA_GRID_VIEW");
        qunsetenv("CHITRA_GRID_VIEW");
        if (locked)
            qputenv("CHITRA_GRID_VIEW", "months");
        const auto restoreEnv = qScopeGuard([&] {
            if (savedEnv.isNull())
                qunsetenv("CHITRA_GRID_VIEW");
            else
                qputenv("CHITRA_GRID_VIEW", savedEnv);
        });
        UiHarness ui;
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()) + "-grid-view", "en", light, seedMultiYearCatalog));
        const QString configPath = ui.dir.filePath("config/chitra/config.toml");
        const auto saved = [&] { QFile f(configPath); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        auto *sheet = named(ui.root, "preferencesSheet");
        QVERIFY(sheet);
        click(ui.window, named(ui.root, "preferencesSection_viewing"));
        settle(ui.window);
        auto *years = named(ui.root, "settingChoice_grid.default_view_years");
        auto *days = named(ui.root, "settingChoice_grid.default_view_days");
        auto *reset = named(ui.root, "settingReset_grid.default_view");
        QVERIFY(years && days && reset);
        QCOMPARE(ui.backend->gridGranularity(), locked ? QString("months") : QString("days"));
        QVERIFY(ui.snapshot("preferences-view"));
        if (locked) {
            QVERIFY(named(ui.root, "settingLockedNote_grid.default_view")->isVisible());
            click(ui.window, years);
            QVERIFY(!years->property("chosen").toBool());
            QVERIFY(saved().isEmpty());
            return;
        }
        QVERIFY(days->property("chosen").toBool());
        QVERIFY(named(ui.root, "settingRestartNote_grid.default_view")->isVisible());
        const QPointF place = years->mapToScene({});
        click(ui.window, years);
        QTRY_COMPARE(saved(), QByteArray("[grid]\ndefault_view = \"years\"\n"));
        settle(ui.window);
        QVERIFY(reset->isVisible());
        QCOMPARE(years->mapToScene({}), place); // the next click finds it where it was
        QVERIFY(years->property("chosen").toBool());
        QCOMPARE(ui.backend->gridGranularity(), QString("days")); // applies at the next start
        click(ui.window, reset);
        QTRY_VERIFY(!saved().contains("default_view"));
        QTRY_VERIFY(days->property("chosen").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #279: a reset for each setting away from its default, by keyboard and mouse, removing the lines and keeping the rest of config.toml; none for a setting
    // the environment sets. "Open Config File" creates a missing file from defaultsText()
    // and hands it to the opener (a stub here), and says so when that fails.
    void preferencesResetAndOpenConfig_data() {
        preferencesSheet_data();
    }

    void preferencesResetAndOpenConfig() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const bool rtl = language == "ar";
        const QByteArray savedEnv = qgetenv("CHITRA_ICLOUD_WRITES");
        qputenv("CHITRA_ICLOUD_WRITES", "1");
        const auto restoreEnv = qScopeGuard([&] {
            if (savedEnv.isNull())
                qunsetenv("CHITRA_ICLOUD_WRITES");
            else
                qputenv("CHITRA_ICLOUD_WRITES", savedEnv);
        });
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        const QString configPath = ui.dir.filePath("config/chitra/config.toml");
        const auto saved = [&] { QFile f(configPath); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
        {
            QFile config(configPath);
            QVERIFY(config.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(config.write("# mine\n[cache]\nlimit_gb = 12\nprepare_previews = false # off\n\n"
                                 "# writes\n[icloud]\nwrites = false\n") > 0);
        }
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 12);

        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        auto *sections = named(ui.root, "preferencesSections");
        QTRY_VERIFY(sections->hasActiveFocus());
        settle(ui.window);
        auto *resetLimit = named(ui.root, "settingReset_cache.limit_gb");
        auto *resetPreviews = named(ui.root, "settingReset_cache.prepare_previews");
        auto *previews = named(ui.root, "settingToggle_cache.prepare_previews");
        auto *autoBox = named(ui.root, "settingAuto_cache.limit_gb");
        QVERIFY(resetLimit && resetPreviews && previews && autoBox);
        QTRY_VERIFY(resetLimit->isVisible());
        QVERIFY(resetPreviews->isVisible());
        // Between the title and the control, mirrored in RTL.
        QCOMPARE(resetPreviews->mapToScene(QPointF()).x() < previews->mapToScene(QPointF()).x(), !rtl);
        auto *resetIface = QAccessible::queryAccessibleInterface(resetPreviews);
        QVERIFY(resetIface);
        QCOMPARE(resetIface->role(), QAccessible::Button);
        QCOMPARE(resetIface->text(QAccessible::Name),
                 QCoreApplication::translate("PreferencesSheet", "Reset %1 to its default")
                     .arg(QCoreApplication::translate("PreferencesSheet", "Download previews ahead of time")));
        QVERIFY(ui.snapshot("preferences-reset"));

        // Keyboard: back from the switch to its reset; Space resets it, the line goes, the
        // rest stays, the switch has the focus, and the restart label still says when.
        previews->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY(resetPreviews->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_COMPARE(saved(), QByteArray("# mine\n[cache]\nlimit_gb = 12\n\n# writes\n[icloud]\nwrites = false\n"));
        QTRY_VERIFY(previews->property("on").toBool());
        QVERIFY(!resetPreviews->isVisible());
        QVERIFY(previews->hasActiveFocus());
        QVERIFY(named(ui.root, "settingRestartNote_cache.prepare_previews")->isVisible());

        // Mouse: the cache limit is back to Auto at once.
        click(ui.window, resetLimit);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 0);
        QTRY_VERIFY(autoBox->property("on").toBool());
        QTRY_COMPARE(saved(), QByteArray("# mine\n[cache]\n\n# writes\n[icloud]\nwrites = false\n"));
        QVERIFY(!resetLimit->isVisible());

        // Again by keyboard, with Return: the focus goes to the setting's control.
        click(ui.window, previews);
        click(ui.window, autoBox);
        QTRY_VERIFY(saved().contains("prepare_previews = false"));
        QTRY_VERIFY(saved().contains("limit_gb = "));
        QTRY_VERIFY(resetLimit->isVisible());
        resetLimit->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 0);
        QTRY_VERIFY(autoBox->hasActiveFocus());
        resetPreviews->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Enter);
        QTRY_VERIFY(previews->hasActiveFocus());
        QTRY_COMPARE(saved(), QByteArray("# mine\n[cache]\n\n# writes\n[icloud]\nwrites = false\n"));
        QVERIFY(dialog->property("opened").toBool()); // Return didn't close the sheet

        // iCloud: the environment sets writes, so it offers no reset.
        QVERIFY(named(ui.root, "settingLockedNote_icloud.writes")->isVisible());
        QVERIFY(!named(ui.root, "settingReset_icloud.writes")->isVisible());

        // Open config file, with none there: created from defaultsText(), then opened.
        QVERIFY(QFile::remove(configPath));
        auto *openButton = named(ui.root, "preferencesOpenConfig");
        auto *footer = named(ui.root, "preferencesFooterNote");
        QVERIFY(openButton && footer);
        const QString footerText = footer->property("text").toString();
        click(ui.window, openButton);
        QTRY_COMPARE(ui.openedUrls.size(), 1);
        QCOMPARE(ui.openedUrls.first(), QUrl::fromLocalFile(configPath));
        QCOMPARE(QString::fromUtf8(saved()), chitra::config::defaultsText());
        // By keyboard, with no app to take it: the footer says so until the sheet closes.
        ui.openerWorks = false;
        openButton->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        const QString expectedOpenErr = QCoreApplication::translate(
            "chitra::Backend", "Couldn’t open %1. Is there an app for text files?").arg(configPath);
        QTRY_COMPARE(footer->property("text").toString(), expectedOpenErr);
        QCOMPARE(ui.openedUrls.size(), 2);
        QCOMPARE(QString::fromUtf8(saved()), chitra::config::defaultsText());
        QVERIFY(ui.snapshot("preferences-open-failed"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(footer->property("text").toString(), footerText);
        // A failure that comes back after the sheet closed isn't shown when it reopens.
        ui.whileOpening = [&] {
            QMetaObject::invokeMethod(dialog, "close");
            QVERIFY(QTest::qWaitFor([&] { return !dialog->property("visible").toBool(); }));
        };
        click(ui.window, openButton);
        QTRY_COMPARE(ui.openedUrls.size(), 3);
        ui.whileOpening = nullptr;
        QTRY_VERIFY(!dialog->property("visible").toBool());
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(footer->property("text").toString(), footerText);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #311: the sheet covers the toast, so its footer says when a setting couldn't be saved
    // or config.toml gains a mistake while it is open, and drops the former once the setting is saved.
    void preferencesShowsSaveProblemsWhileOpen_data() {
        preferencesSheet_data();
    }

    void preferencesShowsSaveProblemsWhileOpen() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        const QString configPath = ui.dir.filePath("config/chitra/config.toml");
        const auto write = [&](const char *text) {
            return writeFile(configPath, text);
        };
        // Valid, but the writer leaves an inline table alone: saving under it fails.
        QVERIFY(write("cache = { limit_gb = 12 }\n"));
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 12);
        ui.window->resize(720, 480); // the smallest window, where the message has least room
        QTRY_COMPARE(ui.window->contentItem()->size(), QSizeF(720, 480));

        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "preferencesSections")->hasActiveFocus());
        settle(ui.window);
        auto *previews = named(ui.root, "settingToggle_cache.prepare_previews");
        auto *footer = named(ui.root, "preferencesFooterNote");
        auto *close = named(ui.root, "preferencesCloseButton");
        QVERIFY(previews && footer && close);
        const QString footerText = footer->property("text").toString();

        previews->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Space);
        const QString saveError = QCoreApplication::translate(
            "chitra::Backend", "Couldn’t save the setting to config.toml. See Diagnostics for details.");
        QTRY_COMPARE(footer->property("text").toString(), saveError);
        QVERIFY(footer->isVisible());
        settle(ui.window);
        // All of it, inside the sheet, and the buttons beside it too.
        auto *content = dialog->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
        const auto inside = [&](QQuickItem *item) {
            return content->mapRectToScene(content->boundingRect())
                .adjusted(-0.5, -0.5, 0.5, 0.5)
                .contains(item->mapRectToScene(item->boundingRect()));
        };
        QVERIFY(inside(footer));
        QVERIFY(inside(close));
        QVERIFY(!footer->property("truncated").toBool());
        QVERIFY(footer->height() >= footer->property("contentHeight").toReal());
        QVERIFY(ui.snapshot("preferences-save-failed"));

        // Fixed in the editor: the setting is saved by the reload, and the footer says so again.
        QVERIFY(write("[cache]\nlimit_gb = 12\n"));
        QTRY_COMPARE(footer->property("text").toString(), footerText);

        QVERIFY(write("[cache]\nlimit_gb = \"lots\"\n"));
        QTRY_COMPARE(footer->property("text").toString(),
                     QCoreApplication::translate(
                         "chitra::Backend", "Some settings in config.toml aren’t valid. See Diagnostics for details."));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Dialogs stay inside the window whatever they hold. Diagnostics grew by a line for each
    // log entry, and the sign-in dialogs were as wide as their longest sentence.
    void dialogsFitTheWindow_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QSize>("size");
        QTest::newRow("en-minimum") << "en" << false << QSize(720, 480);
        QTest::newRow("en-large") << "en" << true << QSize(1280, 800);
        QTest::newRow("ru-minimum") << "ru" << false << QSize(720, 480);
        QTest::newRow("ar-minimum") << "ar" << true << QSize(720, 480);
        QTest::newRow("de-tiled") << "de" << false << QSize(480, 480); // a tiling desktop ignores the minimum
        QTest::newRow("en-largest") << "en" << false << QSize(2560, 1440);
    }

    void dialogsFitTheWindow() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, size);

        QTemporaryDir script;
        // A full log (200 entries), each too long for one line, and one unbroken word.
        const QString sidecar = fakeSidecar(script.path(), R"PY(
for n in range(220):
    print(f'entry {n} ' + 'Batch resolve failed for PrimarySync: connection timed out ' * 3, file=sys.stderr)
print('w' * 400, file=sys.stderr)
print('newest entry', file=sys.stderr, flush=True)
def resume(msg):
    auth(apple_id='')
    emit('capabilities', canAlbums=True, canSharedAlbums=True)
def sync_start(msg):
    print('tall entry ' + 'x' * 1500, file=sys.stderr, flush=True)
    emit('sync_progress', phase='idle', synced=1, total=1)
serve(auth_resume=resume, sync_start=sync_start)
)PY");
        QVERIFY(!sidecar.isEmpty());

        UiHarness ui;
        QVERIFY(ui.init("dialogs-fit-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        [](const QString &dataDir, const QString &rootDir) {
            // 200 albums with names as long as they get, and one photo that can't go in any.
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 199) "
                                        "INSERT INTO albums (source_id, album_id, zone_name, kind, title) "
                                        "SELECT 'icloud', 'long' || i, 'PrimarySync', 'album', "
                                        "substr(replace(hex(zeroblob(120)), '00', 'Wide '), 1, 250) || i FROM n;"
                                        "INSERT INTO sources (source_id, kind, label) VALUES ('icloud_shared', 'icloud_shared', 'Shared');"
                                        "INSERT INTO albums (source_id, album_id, zone_name, kind, title, can_post) VALUES ('icloud_shared', "
                                        "'theirs', '', 'shared', 'Family ' || substr(replace(hex(zeroblob(120)), '00', 'Wide '), 1, 240), 1);"
                                        "UPDATE assets SET zone_name = 'Elsewhere' WHERE asset_id = '2026-12-0';");
        }, sidecar, true));
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        QTRY_VERIFY(ui.backend->debugLogs().join('\n').contains("newest entry"));
        QCOMPARE(ui.backend->debugLogs().size(), 200);
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));

        const QRectF window(QPointF(0, 0), QSizeF(size));
        const auto sceneRect = [](QQuickItem *item) {
            return item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
        };
        const auto dialogRect = [&](QObject *dialog) {
            return sceneRect(qvariant_cast<QQuickItem *>(dialog->property("background")));
        };

        for (const char *name : {"signInDialog", "twoFactorDialog"}) {
            auto *dialog = ui.window->findChild<QObject *>(name);
            QVERIFY(dialog && QMetaObject::invokeMethod(dialog, "open"));
            QTRY_VERIFY(dialog->property("opened").toBool());
            const QRectF rect = dialogRect(dialog);
            QVERIFY2(window.contains(rect) && rect.width() <= 440,
                     qPrintable(QStringLiteral("%1 is %2x%3").arg(name).arg(rect.width()).arg(rect.height())));
            QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
            QTRY_VERIFY(!dialog->property("visible").toBool());
        }

        // Add to Album, in each of its steps.
        QTRY_VERIFY(ui.backend->canAlbums());
        QTRY_COMPARE(ui.backend->userAlbums().size(), 200);
        QTRY_COMPARE(ui.backend->sharedAlbums().size(), 1);
        for (const char *key : {"icloud|2026-12-0", "icloud|2026-12-1"})
            ui.backend->toggleSelected(ui.backend->rowModel()->indexForKey(key));
        ui.root->forceActiveFocus();
        pressChar(ui.window, 'a');
        auto *picker = ui.window->findChild<QObject *>("albumPickerDialog");
        QTRY_VERIFY(picker && picker->property("opened").toBool());
        const auto inOrder = [&](const QStringList &names) {
            settle(ui.window);
            const QRectF frame = dialogRect(picker);
            if (!window.adjusted(20, 20, -20, -20).contains(frame))
                return QStringLiteral("dialog %1x%2").arg(frame.width()).arg(frame.height());
            qreal bottom = frame.top();
            for (const QString &name : names) {
                auto *item = named(ui.root, name);
                if (!item || !item->isVisible())
                    return name + " isn't there";
                const QRectF area = sceneRect(item);
                if (!frame.contains(area) || area.top() < bottom - 0.5 || area.height() < 10
                    || (name.endsWith("Button") && item->width() < item->implicitWidth() - 0.5))
                    return QStringLiteral("%1 at %2-%3").arg(name).arg(area.top()).arg(area.bottom());
                bottom = area.bottom();
            }
            return QString();
        };
        QCOMPARE(inOrder({"albumPickerFilter", "albumPickerList", "albumPickerNewRow", "albumPickerLeftOut",
                          "albumPickerCancelButton"}), QString());
        QCOMPARE(named(ui.root, "albumPickerList")->property("count").toInt(), 201);
        QVERIFY(named(ui.root, "albumPickerList")->height() >= 60);
        if (size.width() > 1440) { // twelve and a half albums and the heading, where there is room
            QCOMPARE(dialogRect(picker).width(), 520.0);
            QCOMPARE(named(ui.root, "albumPickerList")->height(), 12.5 * 38 + 28);
        }
        auto *longTitle = named(ui.root, "albumPickerRowTitle");
        QVERIFY(longTitle && longTitle->property("truncated").toBool());
        QVERIFY(sceneRect(named(ui.root, "albumPickerRow_0")).contains(sceneRect(longTitle)));
        QVERIFY(ui.snapshot("album-picker"));
        auto *albumFilter = named(ui.root, "albumPickerFilter");
        albumFilter->setProperty("text", QString(255, QChar(0x9F98))); // as wide as 255 characters get
        QCOMPARE(inOrder({"albumPickerFilter", "albumPickerNewRow", "albumPickerLeftOut", "albumPickerCancelButton"}), QString());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(named(ui.root, "albumPickerName")->hasActiveFocus());
        QCOMPARE(inOrder({"albumPickerName", "albumPickerCount", "albumPickerCreateButton"}), QString());
        QVERIFY(ui.snapshot("album-picker-name"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!picker->property("visible").toBool());
        ui.root->forceActiveFocus();
        pressChar(ui.window, 'a');
        QTRY_VERIFY(picker->property("opened").toBool());
        typeText(ui.window, "family");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(named(ui.root, "albumPickerPostButton")->hasActiveFocus());
        QCOMPARE(inOrder({"albumPickerPostAudience", "albumPickerPostLocation", "albumPickerPostLeftOut", "albumPickerPostButton"}), QString());
        QVERIFY(ui.snapshot("album-picker-post"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!picker->property("visible").toBool());
        ui.backend->clearSelection();

        ui.root->forceActiveFocus();
        pressChar(ui.window, 'D');
        auto *diagnostics = ui.window->findChild<QObject *>("debugDialog");
        QTRY_VERIFY(diagnostics && diagnostics->property("opened").toBool());
        // Let the cache numbers arrive, then the size must hold.
        QTRY_VERIFY(ui.backend->thumbnailFiles() > 0);
        QTRY_VERIFY(window.adjusted(20, 20, -20, -20).contains(dialogRect(diagnostics)));
        const QRectF rect = dialogRect(diagnostics);
        const bool large = size.width() > 1440;
        QVERIFY2(large ? rect.width() == 760 && rect.height() > 500 && rect.height() <= 620
                       : rect.width() <= 560 && rect.height() <= 440,
                 qPrintable(QStringLiteral("Diagnostics is %1x%2").arg(rect.width()).arg(rect.height())));

        // Every button is inside, whole, and clear of the others and of the log.
        auto *log = named(ui.root, "debugLog");
        QVERIFY(log && log->height() >= 60 && rect.contains(sceneRect(log)));
        // It has the focus on opening, so a screen reader needs a name for it.
        QVERIFY(log->hasActiveFocus());
        QAccessibleInterface *accessibleLog = QAccessible::queryAccessibleInterface(log);
        QVERIFY(accessibleLog && accessibleLog->role() == QAccessible::Pane);
        QCOMPARE(accessibleLog->text(QAccessible::Name), QCoreApplication::translate("Main", "Diagnostics"));
        QList<QRectF> taken{sceneRect(log)};
        for (const char *name : {"clearCacheButton", "copyDiagnosticsButton", "debugCloseButton"}) {
            auto *button = named(ui.root, name);
            QVERIFY2(button && button->isVisible(), name);
            const QRectF area = sceneRect(button);
            QVERIFY2(rect.contains(area) && button->width() >= button->implicitWidth() - 0.5, name);
            for (const QRectF &other : std::as_const(taken))
                QVERIFY2(!other.intersects(area), name);
            taken << area;
        }

        // It opens at the newest entry, wraps the unbroken word, and scrolls to the oldest.
        const auto logAtEnd = [&] {
            return qAbs(log->property("contentY").toReal() + log->height() - log->property("contentHeight").toReal()) < 1;
        };
        QVERIFY(log->property("contentHeight").toReal() > 10 * log->height());
        QCOMPARE(log->property("contentWidth").toReal(), log->width());
        QTRY_VERIFY(logAtEnd());
        QVERIFY(ui.snapshot("diagnostics"));
        const qreal end = log->property("contentY").toReal();
        wheel(ui.window, log, 120);
        QTRY_VERIFY(log->property("contentY").toReal() < end - 20);
        pressKey(ui.window, Qt::Key_Home);
        QTRY_COMPARE(log->property("contentY").toReal(), 0.0);
        pressKey(ui.window, Qt::Key_PageDown);
        QVERIFY(log->property("contentY").toReal() > 0);
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(logAtEnd());

        // The text stays clear of the scroll bar, on either side.
        auto *text = named(ui.root, "debugLogText");
        QObject *barObject = nullptr;
        for (QQuickItem *child : log->childItems())
            if (child->inherits("QQuickScrollBar"))
                barObject = child;
        auto *bar = qobject_cast<QQuickItem *>(barObject);
        QVERIFY(text && bar && bar->property("size").toReal() < 1);
        const QRectF textArea = sceneRect(text), barArea = sceneRect(bar);
        QVERIFY2(textArea.right() <= barArea.left() + 0.5 || textArea.left() >= barArea.right() - 0.5,
                 qPrintable(QStringLiteral("text %1-%2, bar %3-%4").arg(textArea.left()).arg(textArea.right())
                                .arg(barArea.left()).arg(barArea.right())));

        // Entries that replace old ones, taller or shorter, keep the newest in view...
        const qreal shortLog = log->property("contentHeight").toReal();
        ui.backend->refreshNow();
        QTRY_VERIFY(ui.backend->debugLogs().last().contains("tall entry"));
        QTRY_VERIFY(log->property("contentHeight").toReal() > shortLog);
        QTRY_VERIFY(logAtEnd());
        const auto appendShort = [&] {
            const QStringList old = ui.backend->debugLogs();
            click(ui.window, named(ui.root, "clearCacheButton"));
            return QTest::qWaitFor([&] { return ui.backend->debugLogs() != old; }, 5000);
        };
        const qreal tallLog = log->property("contentHeight").toReal();
        QVERIFY(appendShort());
        QTRY_VERIFY(log->property("contentHeight").toReal() < tallLog);
        QTRY_VERIFY(logAtEnd());
        // ...unless scrolled away from it. A click in the text leaves the keys scrolling.
        click(ui.window, log);
        QVERIFY(text->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Home);
        QCOMPARE(log->property("contentY").toReal(), 0.0);
        pressKey(ui.window, Qt::Key_Down);
        const qreal reading = log->property("contentY").toReal();
        QVERIFY(reading > 0);
        QVERIFY(appendShort());
        settle(ui.window);
        QCOMPARE(log->property("contentY").toReal(), reading);
        pressKey(ui.window, Qt::Key_End);
        QVERIFY(logAtEnd());

        // Tab reaches the buttons and Return presses them.
        auto *close = named(ui.root, "debugCloseButton");
        for (int i = 0; i < 8 && !close->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(close->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!diagnostics->property("visible").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void sheetsFollowTheWindow_data() {
        QTest::addColumn<QSize>("window");
        QTest::addColumn<QSizeF>("preferences");
        QTest::addColumn<qreal>("shortcuts");
        QTest::newRow("laptop") << QSize(1440, 900) << QSizeF(720, 640) << 1232.0;
        QTest::newRow("largest") << QSize(2560, 1440) << QSizeF(920, 760) << 1360.0;
        QTest::newRow("wide-and-short") << QSize(3440, 800) << QSizeF(720, 640) << 1232.0;
        QTest::newRow("tiled") << QSize(480, 480) << QSizeF(432, 432) << 432.0;
    }

    void sheetsFollowTheWindow() {
        QFETCH(QSize, window);
        QFETCH(QSizeF, preferences);
        QFETCH(qreal, shortcuts);
        UiHarness ui;
        QVERIFY(ui.init("sheets-follow-" + QString::fromLatin1(QTest::currentDataTag()), "en", false, seedMultiYearCatalog));
        ui.window->resize(window);
        QTRY_COMPARE(ui.root->size().toSize(), window);
        const auto open = [&](const char *name, Qt::Key key, Qt::KeyboardModifiers modifiers) {
            ui.root->forceActiveFocus();
            pressKey(ui.window, key, modifiers);
            auto *popup = ui.window->findChild<QObject *>(name);
            const bool opened = QTest::qWaitFor([&] { return popup->property("opened").toBool(); });
            settle(ui.window);
            return opened ? popup : nullptr;
        };
        auto *sheet = open("preferencesDialog", Qt::Key_Comma, Qt::ControlModifier);
        QVERIFY(sheet);
        QCOMPARE(QSizeF(sheet->property("width").toReal(), sheet->property("height").toReal()), preferences);
        // The settings keep most of a narrow sheet.
        auto *sections = named(ui.root, "preferencesSections");
        auto *settings = named(ui.root, "preferencesSettings");
        QVERIFY(sections->width() <= 160 && settings->width() > 1.5 * sections->width());
        // And every setting's text has room for words, beside its control or above it, and every
        // control is clear of the edge.
        QStringList rows;
        const std::function<void(QQuickItem *)> visit = [&](QQuickItem *item) {
            if (!item->isVisible())
                return;
            const qreal text = item->property("contentWidth").toReal();
            if (item->property("wrapMode").toInt() == 4 && item->property("lineCount").toInt() > 6)
                rows << QStringLiteral("%1 px: %2").arg(text).arg(item->property("text").toString());
            if (item->objectName().startsWith("setting") && sceneRect(item).right() > sceneRect(settings).right())
                rows << item->objectName() + " is cut off";
            for (QQuickItem *child : item->childItems())
                visit(child);
        };
        visit(settings);
        QVERIFY2(rows.isEmpty(), qPrintable(rows.join('\n')));
        QVERIFY(ui.snapshot("preferences"));
        QVERIFY(QMetaObject::invokeMethod(sheet, "close"));
        QTRY_VERIFY(!sheet->property("visible").toBool());

        auto *help = ui.window->findChild<QObject *>("help");
        ui.root->forceActiveFocus();
        pressChar(ui.window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        settle(ui.window);
        QCOMPARE(help->property("width").toReal(), shortcuts);
        QVERIFY(ui.snapshot("shortcuts"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A tiling desktop makes windows narrower than Chitra's minimum. No question may lose a
    // button there, in any language.
    void questionsFitATiledWindow() {
        UiHarness ui;
        QVERIFY(ui.init("questions-tiled", "en", false, seedMultiYearCatalog));
        const QSize size(480, 480);
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        const QList<std::pair<QString, int>> dialogs = { // and how many buttons it has
            {"signInDialog", 2}, {"twoFactorDialog", 2}, {"accountDialog", 2}, {"uploadConfirmDialog", 2},
            {"deleteDialog", 3}, {"deleteAlbumDialog", 2}, {"renameAlbumDialog", 2}, {"removePostsDialog", 2}, {"goToDateDialog", 2}, {"aboutDialog", 1}};
        ui.window->findChild<QObject *>("deleteDialog")->setProperty("albumId", "TRIP"); // offers Remove from Album
        const QStringList catalogs = QDir(":/i18n").entryList({"*.json"});
        QVERIFY(catalogs.size() > 10);
        for (const QString &catalog : catalogs) {
            const QString language = QFileInfo(catalog).completeBaseName();
            QVERIFY(writeFile(ui.dir.filePath("language"), language.toUtf8()));
            QTRY_COMPARE(ui.translator->language(), language);
            for (const auto &[name, count] : dialogs) {
                auto *dialog = ui.window->findChild<QObject *>(name);
                QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
                QTRY_VERIFY(dialog->property("opened").toBool());
                settle(ui.window);
                const QString where = name + " in " + language;
                const QRectF frame = sceneRect(dialog->property("background").value<QQuickItem *>());
                QVERIFY2(QRectF(QPointF(0, 0), QSizeF(size)).contains(frame), qPrintable(where));
                QList<QRectF> buttons;
                const std::function<void(QQuickItem *)> visit = [&](QQuickItem *item) {
                    if (!item->isVisible())
                        return;
                    if (item->inherits("QQuickAbstractButton") && item->objectName().endsWith("Button")) {
                        const QRectF rect = sceneRect(item);
                        const QString what = QStringLiteral("%1: %2 is %3 of %4 wide").arg(where, item->objectName())
                                                 .arg(rect.width()).arg(item->implicitWidth());
                        QVERIFY2(frame.contains(rect) && rect.width() >= item->implicitWidth() - 0.5, qPrintable(what));
                        for (const QRectF &other : std::as_const(buttons))
                            QVERIFY2(!rect.intersects(other), qPrintable(what));
                        buttons << rect;
                    }
                    for (QQuickItem *child : item->childItems())
                        visit(child);
                };
                visit(dialog->property("contentItem").value<QQuickItem *>());
                if (QTest::currentTestFailed()) {
                    ui.snapshot("failure");
                    return;
                }
                QVERIFY2(buttons.size() >= count, qPrintable(QStringLiteral("%1: %2 buttons").arg(where).arg(buttons.size())));
                if (language == "de")
                    QVERIFY(ui.snapshot(name));
                QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
                QTRY_VERIFY(!dialog->property("visible").toBool());
            }
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The language can change while Chitra runs: whatever is on screen then says what it says after a start in it.
    void languageSwitchReachesEveryText() {
        struct Place {
            QString name;
            std::function<void(UiHarness &)> open, close;
            std::function<bool(UiHarness &)> isOpen;
        };
        const auto shows = [](const char *name) {
            return [=](UiHarness &ui) {
                const QObject *found = ui.window->findChild<QObject *>(name); // an item or a popup
                if (!found)
                    found = named(ui.root, name);
                return found && found->property("visible").toBool();
            };
        };
        const auto grouped = [](const char *by) { return [=](UiHarness &ui) { return ui.backend->gridGranularity() == by; }; };
        const auto toDays = [](UiHarness &ui) { ui.backend->setGridGranularity("days"); };
        const auto toPhotos = [](UiHarness &ui) { ui.backend->setView("all"); };
        const auto call = [](const char *name, const char *method) {
            return [=](UiHarness &ui) { QMetaObject::invokeMethod(ui.window->findChild<QObject *>(name), method); };
        };
        QList<Place> places = {
            {"grid", [](UiHarness &) {}, [](UiHarness &) {}, shows("gridList")},
            {"selection", [](UiHarness &ui) { ui.backend->toggleSelected(0); ui.backend->toggleSelected(1); },
                          [](UiHarness &ui) { ui.backend->clearSelection(); },
                          [](UiHarness &ui) { return ui.backend->selectedCount() == 2; }},
            {"months", [](UiHarness &ui) { ui.backend->setGridGranularity("months"); }, toDays, grouped("months")},
            {"years", [](UiHarness &ui) { ui.backend->setGridGranularity("years"); }, toDays, grouped("years")},
            {"all", [](UiHarness &ui) { ui.backend->setGridGranularity("all"); }, toDays, grouped("all")},
            {"heatmap", [](UiHarness &ui) { ui.backend->toggleTimelineStyle(); }, [](UiHarness &ui) { ui.backend->toggleTimelineStyle(); },
                        shows("heatmapTimeline")},
            {"empty view", [](UiHarness &ui) { ui.backend->setView("edited"); }, toPhotos, shows("emptyState")},
            {"map", [](UiHarness &ui) { ui.backend->openMap(); }, toPhotos, shows("mapView")},
            {"viewer", [](UiHarness &ui) { ui.backend->openViewer(0); pressChar(ui.window, 'i'); },
                       [](UiHarness &ui) { pressChar(ui.window, 'i'); ui.backend->closeViewer(); }, shows("infoPanel")},
            {"search", [](UiHarness &ui) { pressChar(ui.window, '/'); }, [](UiHarness &ui) { pressKey(ui.window, Qt::Key_Escape); },
                       shows("searchShelf")},
            {"menu", [](UiHarness &ui) { QMetaObject::invokeMethod(ui.window, "toggleApplicationMenu", Q_ARG(QVariant, false)); },
                     call("applicationMenu", "close"), shows("applicationMenu")}};
        for (const char *name : {"help", "signInDialog", "twoFactorDialog", "accountDialog", "deleteDialog", "deleteAlbumDialog",
                                 "renameAlbumDialog", "debugDialog", "preferencesDialog", "signOutDialog", "goToDateDialog", "aboutDialog"})
            places << Place{name, call(name, "open"), call(name, "close"), shows(name)};

        const auto texts = [](UiHarness &ui) {
            QSet<QString> found;
            const std::function<void(QQuickItem *)> visit = [&](QQuickItem *item) {
                if (!item->isVisible())
                    return;
                for (const char *property : {"text", "placeholderText", "Accessible.name"})
                    if (const QString text = QQmlProperty(item, property, qmlContext(item)).read().toString(); !text.isEmpty())
                        found << item->objectName() + ": " + text;
                for (QQuickItem *child : item->childItems())
                    visit(child);
            };
            visit(ui.root);
            return found;
        };
        QSet<QString> german;
        {
            UiHarness ui;
            QVERIFY(ui.init("language-start", "de", false, seedMultiYearCatalog));
            for (const Place &place : std::as_const(places)) {
                place.open(ui);
                QVERIFY2(QTest::qWaitFor([&] { return place.isOpen(ui); }), qPrintable(place.name + " didn't open"));
                settle(ui.window);
                german += texts(ui);
                place.close(ui);
                settle(ui.window);
            }
        }
        UiHarness ui;
        QVERIFY(ui.init("language-switch", "en", false, seedMultiYearCatalog));
        const auto switchTo = [&](const QString &language) {
            return writeFile(ui.dir.filePath("language"), language.toUtf8())
                && QTest::qWaitFor([&] { return ui.translator->language() == language; });
        };
        for (const Place &place : std::as_const(places)) {
            place.open(ui);
            QVERIFY2(QTest::qWaitFor([&] { return place.isOpen(ui); }), qPrintable(place.name + " didn't open"));
            settle(ui.window);
            // Bare numbers aside: which years are in view can differ between the two windows.
            QSet<QString> english = texts(ui) - german;
            english.removeIf([](const QString &text) {
                return std::none_of(text.cbegin() + text.indexOf(": "), text.cend(), [](QChar c) { return c.isLetter(); });
            });
            QVERIFY(!english.isEmpty());
            QVERIFY(switchTo("de"));
            QSet<QString> stale;
            const bool all = QTest::qWaitFor([&] { stale = texts(ui) & english; return stale.isEmpty(); });
            QVERIFY2(all, qPrintable(place.name + ":\n" + QStringList(stale.values()).join('\n')));
            QVERIFY(switchTo("en"));
            place.close(ui);
            settle(ui.window);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // In a window too short for it, a menu scrolls: with the wheel, and after the focused item.
    void menuScrollsInAShortWindow() {
        UiHarness ui;
        QVERIFY(ui.init("menu-short-window", "en", false, seedMultiYearCatalog));
        const QSize size(480, 150);
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        const auto open = [&](bool keyboard = false) {
            QMetaObject::invokeMethod(ui.window, "toggleApplicationMenu", Q_ARG(QVariant, keyboard));
            const bool opened = QTest::qWaitFor([&] {
                return menu->property("opened").toBool() && menu->property("opacity").toDouble() == 1.0; });
            settle(ui.window);
            return opened;
        };
        QVERIFY(open(true));
        auto *scroll = menu->property("contentItem").value<QQuickItem *>();
        const auto rectOf = [&](const char *name) {
            auto *item = named(scroll, name);
            return item->mapRectToScene(item->boundingRect());
        };
        const QRectF view = scroll->mapRectToScene(scroll->boundingRect());
        QVERIFY(QRectF(0, 0, size.width(), size.height()).adjusted(8, 8, -8, -8).contains(view));
        QVERIFY(view.contains(rectOf("contextMenuItem_appPreferences")));
        QVERIFY(!view.intersects(rectOf("contextMenuItem_appQuit")));

        pressKey(ui.window, Qt::Key_End);
        settle(ui.window);
        QVERIFY(named(scroll, "contextMenuItem_appQuit")->hasActiveFocus());
        QVERIFY(view.contains(rectOf("contextMenuItem_appQuit")));
        // Scrolled away with the wheel, it isn't what Return presses.
        wheelAt(ui.window, view.center().toPoint(), 120 * 4);
        QTRY_VERIFY(!view.intersects(rectOf("contextMenuItem_appQuit")));
        settle(ui.window);
        QVERIFY(!named(scroll, "contextMenuItem_appQuit")->hasActiveFocus());
        ui.window->resize(480, 140); // which focuses nothing again
        QTRY_COMPARE(ui.root->height(), 140.0);
        settle(ui.window);
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        settle(ui.window);
        pressKey(ui.window, Qt::Key_Return);
        settle(ui.window);
        QVERIFY(menu->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Home);
        settle(ui.window);
        QVERIFY(view.contains(rectOf("contextMenuItem_appPreferences")));

        // The window gets shorter under the open menu: the focused item stays in sight.
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Down);
        settle(ui.window);
        auto *third = named(scroll, "contextMenuItem_appConnectAgents");
        QVERIFY(third->hasActiveFocus());
        ui.window->resize(480, 100);
        QTRY_COMPARE(ui.root->height(), 100.0);
        settle(ui.window);
        QVERIFY(third->hasActiveFocus());
        QVERIFY(scroll->mapRectToScene(scroll->boundingRect()).contains(rectOf("contextMenuItem_appConnectAgents")));
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        settle(ui.window);

        wheelAt(ui.window, view.center().toPoint(), -120 * 4);
        QTRY_VERIFY(view.contains(rectOf("contextMenuItem_appQuit")));
        settle(ui.window);
        click(ui.window, named(scroll, "contextMenuItem_appAbout"));
        QTRY_VERIFY(ui.window->findChild<QObject *>("aboutDialog")->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.window->findChild<QObject *>("aboutDialog")->property("visible").toBool());

        QVERIFY(open()); // from the top again
        QVERIFY(view.contains(rectOf("contextMenuItem_appPreferences")));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void dialogContentLoadsOnFirstOpen_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << "en" << false;
        QTest::newRow("light-ar") << "ar" << true;
    }

    // The occasional dialogs cost nothing until used. The first open must still be a whole
    // dialog from its first frame, with the focus and the keys it has on every later one.
    void dialogContentLoadsOnFirstOpen() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        QVERIFY(ui.init("dialogs-first-open-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog));
        const QList<std::array<QString, 3>> dialogs = {
            // dialog, its loader, the item focused on opening
            {"signInDialog", "signInSheetLoader", "appleIdField"},
            {"twoFactorDialog", "twoFactorSheetLoader", "twoFactorCodeField"},
            {"accountDialog", "accountSheetLoader", "keepLibraryButton"},
            {"uploadConfirmDialog", "uploadConfirmSheetLoader", "uploadConfirmAddButton"},
            {"deleteDialog", "deleteSheetLoader", "deleteCancelButton"},
            {"deleteAlbumDialog", "deleteAlbumSheetLoader", "deleteAlbumCancelButton"},
            {"renameAlbumDialog", "renameAlbumSheetLoader", "renameAlbumName"},
            {"removePostsDialog", "removePostsSheetLoader", "removePostsCancelButton"},
            {"debugDialog", "debugSheetLoader", "debugLog"},
        };
        const auto loaderOf = [&](const std::array<QString, 3> &d) {
            auto *dialog = ui.window->findChild<QObject *>(d[0]);
            return dialog ? dialog->property("contentItem").value<QQuickItem *>() : nullptr;
        };
        for (const auto &d : dialogs) {
            auto *loader = loaderOf(d);
            QVERIFY2(loader && loader->objectName() == d[1], qPrintable(d[0]));
            QVERIFY2(!loader->property("item").value<QObject *>(), qPrintable(d[0] + " loaded at startup"));
        }

        for (const auto &d : dialogs) {
            auto *dialog = ui.window->findChild<QObject *>(d[0]);
            QList<QSizeF> frames[2];
            for (auto &sizes : frames) {
                ui.root->forceActiveFocus();
                // As each frame is taken over, while this thread waits for it. A queued signal could tell of a
                // frame from before the dialog opened, where a thread of its own renders (on a GPU).
                const auto watch = connect(ui.window, &QQuickWindow::afterSynchronizing, this, [&] {
                    if (dialog->property("visible").toBool())
                        sizes << QSizeF(dialog->property("width").toReal(), dialog->property("height").toReal());
                }, Qt::DirectConnection);
                const auto unwatch = qScopeGuard([&] { disconnect(watch); });  // also when a check fails
                QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
                // Before any event is handled: the content is already there.
                QVERIFY2(loaderOf(d)->property("item").value<QObject *>(), qPrintable(d[0]));
                QTRY_VERIFY(dialog->property("opened").toBool());
                QTRY_VERIFY2(ui.window->activeFocusItem() && ui.window->activeFocusItem()->objectName() == d[2],
                             qPrintable(d[0]));
                QTRY_VERIFY(!sizes.isEmpty());
                settle(ui.window);
                QCOMPARE(sizes.first(), QSizeF(dialog->property("width").toReal(), dialog->property("height").toReal()));
                ui.snapshot(d[0]);
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY2(!dialog->property("visible").toBool(), qPrintable(d[0]));
            }
            // The Diagnostics text grows as cache numbers and log lines arrive.
            if (d[0] != "debugDialog")
                QCOMPARE(frames[0].first(), frames[1].first());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void diagnosticsAndKeyboardCombinations() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("workflow-diag-keys", "en", false, seedMultiYearCatalog));

        // Seed a real dummy file in Tier-2 originals cache so Clear Cache has observable disk effect.
        const QString cachedOrig = ui.backend->cacheManager()->storeBytes(
            "icloud|2019-03-0", chitra::CacheTier::Original, ".png", QByteArray(4096, 'X'));
        QVERIFY(!cachedOrig.isEmpty() && QFileInfo::exists(cachedOrig));

        // Open Diagnostics via D key.
        pressChar(ui.window, 'D');
        auto *diagnostics = ui.window->findChild<QObject *>("debugDialog");
        QVERIFY(diagnostics);
        QTRY_VERIFY(diagnostics->property("opened").toBool());
        QVERIFY(ui.snapshot("diagnostics"));

        // Verify dialogTyping suppresses bare shortcuts (pressing S must NOT close the sidebar!).
        auto *sidebar = named(ui.root, "sidebar");
        QVERIFY(sidebar && sidebar->isVisible());
        pressChar(ui.window, 'S');
        QTest::qWait(50);
        QVERIFY(sidebar->isVisible());

        // Click Clear Cache -> verify original file evicted from disk and toast appears.
        click(ui.window, named(ui.root, "clearCacheButton"));
        QTRY_VERIFY(!QFileInfo::exists(cachedOrig));
        QTRY_VERIFY(ui.backend->noticeMessage().contains("Cleared", Qt::CaseInsensitive));

        // Esc closes Diagnostics.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!diagnostics->property("visible").toBool());

        // ? opens keyboard shortcuts overlay; Esc closes it.
        pressChar(ui.window, '?');
        auto *help = ui.window->findChild<QObject *>("help");
        QVERIFY(help);
        QTRY_VERIFY(help->property("opened").toBool());
        QVERIFY(ui.snapshot("shortcuts"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        // Keyboard navigation combinations: Right/L, Down/J, Up/K, PgDown, PgUp, End, Home, X, Space.
        QCOMPARE(ui.backend->focusedIndex(), 0);
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->focusedIndex(), 1);
        pressChar(ui.window, 'L');
        QTRY_COMPARE(ui.backend->focusedIndex(), 2);
        pressChar(ui.window, 'H');
        QTRY_COMPARE(ui.backend->focusedIndex(), 1);
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(ui.backend->focusedIndex() > 1);
        const int afterDown = ui.backend->focusedIndex();
        pressKey(ui.window, Qt::Key_Up);
        QTRY_VERIFY(ui.backend->focusedIndex() < afterDown);
        pressKey(ui.window, Qt::Key_PageDown);
        QTRY_VERIFY(ui.backend->focusedIndex() > 10);
        pressKey(ui.window, Qt::Key_End);
        QTRY_COMPARE(ui.backend->focusedIndex(), ui.backend->totalCount() - 1);
        pressKey(ui.window, Qt::Key_Home);
        QTRY_COMPARE(ui.backend->focusedIndex(), 0);

        pressChar(ui.window, 'X');
        QTRY_COMPARE(ui.backend->selectedCount(), 1);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(ui.backend->selectedCount(), 0);

        // Clear Cache emptied the display tier and there is no sidecar, so the photo
        // about to open is downloaded again first; offline, it would fail to load.
        const QString focusedKey = ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex());
        QImage display(96, 72, QImage::Format_RGB32);
        display.fill(QColor("#208050"));
        QByteArray displayPng;
        QBuffer displayBuffer(&displayPng);
        QVERIFY(displayBuffer.open(QIODevice::WriteOnly) && display.save(&displayBuffer, "PNG"));
        QVERIFY(!ui.backend->cacheManager()->storeBytes(focusedKey, chitra::CacheTier::Display, "png", displayPng).isEmpty());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_COMPARE(named(ui.root, "viewerImage")->property("status").toInt(), 1); // Image.Ready
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // Sidebar collapse S toggles visibility and widens gridArea.
        auto *gridArea = named(ui.root, "gridArea");
        const qreal widthOpen = gridArea->width();
        pressChar(ui.window, 'S');
        QTRY_VERIFY(!sidebar->isVisible());
        QTRY_VERIFY(gridArea->width() > widthOpen + 150);
        pressChar(ui.window, 'S');
        QTRY_VERIFY(sidebar->isVisible());

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void helpOverlayQuestionMarkShowsAndHides() {
        UiHarness ui;
        QVERIFY(ui.init("help-toggle", "en", false, seedMultiYearCatalog));
        auto *help = ui.window->findChild<QObject *>("help");
        QVERIFY(help);
        for (int round = 0; round < 2; ++round) {
            pressChar(ui.window, '?');
            QTRY_VERIFY(help->property("opened").toBool());
            pressChar(ui.window, '?');
            QTRY_VERIFY(!help->property("visible").toBool());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #513: loaded on first use; in a normal window every group fits without scrolling, each
    // key on a cap of its own. Rows that need iCloud writes or a Shared Library aren't there.
    void shortcutsPanelLoadsOnFirstUseAndShowsEveryGroup() {
        UiHarness ui;
        ui.icloudWrites = false;
        QVERIFY(ui.init("shortcuts-groups", "en", false, seedMultiYearCatalog));
        ui.window->resize(1280, 800);
        QTRY_COMPARE(ui.root->width(), 1280.0);
        settle(ui.window);
        auto *help = ui.window->findChild<QObject *>("help");
        QVERIFY(help);
        auto *loader = help->property("contentItem").value<QQuickItem *>();
        QVERIFY(loader && loader->objectName() == "shortcutsLoader");
        QVERIFY(!loader->property("item").value<QObject *>());
        QVERIFY(!named(ui.root, "shortcutsPanel"));

        pressChar(ui.window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        settle(ui.window);
        const QList<QPair<QString, QStringList>> expected = {
            {"move", {"← / → / ↑ / ↓ / H / J / K / L", "PgUp / PgDn", "Home / End", "g g / G", "[ / ]", "Ctrl+G", "Alt+← / Alt+→"}},
            {"views", {"1 / 2 / 3 / 4", "+ / - / 0 / Ctrl+= / Ctrl+- / Ctrl+0", "Ctrl+wheel / pinch", "P", "+ / - / 0", "T", "S", "Tab / Enter", "I"}},
            {"select", {"X", "Shift+X", "Ctrl+A", "Shift+Click", "Ctrl+Click", "Esc"}},
            {"photos", {"Enter / Space", "Ctrl+C", "Ctrl+S", "Ctrl+Shift+S", "Ctrl+O", "Menu / Shift+F10"}},
            {"viewer", {"← / →", "← / → / ↑ / ↓ / H / J / K / L", "+ / - / 0 / 1", "Space", "← / →", ", / .", "Shift+Space / Hold", "M", "Shift+S", "Esc"}},
            {"search", {"/ / Ctrl+F", "↓", "← / → / Enter", "Del", "Shift+← / Shift+→", "Esc", "R", "Shift+R"}},
            {"chitra", {"Ctrl+,", "D", "?", "Q"}},
        };
        auto *scroll = named(ui.root, "helpScroll");
        QVERIFY(scroll);
        QVERIFY2(scroll->property("contentHeight").toReal() <= scroll->height() + 0.5,
                 qPrintable(QString("%1 in %2").arg(scroll->property("contentHeight").toReal()).arg(scroll->height())));
        QList<QRectF> places;
        QSet<int> columns;
        for (const auto &[id, keys] : expected) {
            auto *group = named(ui.root, "shortcutGroup_" + id);
            QVERIFY2(group && group->isVisible(), qPrintable(id));
            QCOMPARE(shortcutKeys(group), keys);
            QVERIFY2(inViewport(group, scroll), qPrintable(id));
            auto *heading = QAccessible::queryAccessibleInterface(named(group, "shortcutHeading"));
            QVERIFY(heading);
            QCOMPARE(heading->role(), QAccessible::Heading);
            const QRectF place = group->mapRectToScene(group->boundingRect());
            for (const QRectF &other : std::as_const(places))
                QVERIFY2(!place.intersects(other), qPrintable(id));
            places << place;
            columns << qRound(place.x());
        }
        QCOMPARE(columns.size(), 3);

        // Ctrl+G is two caps, and one name for a screen reader.
        const auto rows = allNamed(ui.root, "shortcutRow");
        const auto goToDate = std::find_if(rows.begin(), rows.end(),
                                           [](QQuickItem *row) { return row->property("keys").toString() == "Ctrl+G"; });
        QVERIFY(goToDate != rows.end());
        const auto caps = allNamed(*goToDate, "keyCap");
        QCOMPARE(caps.size(), 2);
        QCOMPARE(caps.at(0)->property("modelData").toString(), QString("Ctrl"));
        QCOMPARE(caps.at(1)->property("modelData").toString(), QString("G"));
        QVERIFY(caps.at(0)->mapToScene(QPointF(caps.at(0)->width(), 0)).x() <= caps.at(1)->mapToScene(QPointF()).x());
        auto *accessible = QAccessible::queryAccessibleInterface(*goToDate);
        QVERIFY(accessible);
        QCOMPARE(accessible->text(QAccessible::Name), QString("Ctrl+G, Go to a date"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Typing filters at once; Esc clears, then closes; ? closes only from an empty field.
    void shortcutsPanelFiltersAsYouType() {
        UiHarness ui;
        QVERIFY(ui.init("shortcuts-filter", "en", false, seedMultiYearCatalog));
        ui.window->resize(1280, 800);
        QTRY_COMPARE(ui.root->width(), 1280.0);
        auto *help = ui.window->findChild<QObject *>("help");
        const auto type = [&](const char *text) {
            for (const char *p = text; *p; ++p)
                pressChar(ui.window, *p);
            settle(ui.window);
        };
        const auto open = [&] {
            pressChar(ui.window, '?');
            QTRY_VERIFY(help->property("opened").toBool());
            settle(ui.window);
        };
        open();
        auto *field = named(ui.root, "shortcutFilter");
        QVERIFY(field && field->hasActiveFocus());
        const QStringList all = shortcutKeys(ui.root);
        const qreal fieldY = field->mapToScene(QPointF()).y();
        const qreal fullHeight = help->property("height").toReal();

        // By what it does; letters that are shortcuts themselves only type.
        type("video");
        QCOMPARE(shortcutKeys(named(ui.root, "shortcutGroup_photos")), QStringList({"Ctrl+C", "Ctrl+O"}));
        QVERIFY(!named(ui.root, "shortcutGroup_move")->isVisible());
        // The panel gets shorter without moving the field being typed in.
        QVERIFY(help->property("height").toReal() < fullHeight - 100);
        QCOMPARE(field->mapToScene(QPointF()).y(), fieldY);
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(help->property("opened").toBool());
        QCOMPARE(field->property("text").toString(), QString());
        settle(ui.window);
        QCOMPARE(shortcutKeys(ui.root), all);
        QCOMPARE(help->property("height").toReal(), fullHeight);

        // Every word counts, in any case, in keys and text alike.
        type("CTRL date");
        QCOMPARE(shortcutKeys(ui.root), QStringList({"Ctrl+G"}));
        pressKey(ui.window, Qt::Key_Escape);

        // A heading keeps its whole group, at the top of the first column.
        type("move around");
        QCOMPARE(shortcutKeys(ui.root).size(), 7);
        QVERIFY(named(ui.root, "shortcutGroup_move")->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        type("chitra");
        QCOMPARE(shortcutKeys(ui.root), QStringList({"Ctrl+,", "D", "?", "Q"}));
        QCOMPARE(named(ui.root, "shortcutGroup_chitra")->position(), QPointF(0, 0));
        pressKey(ui.window, Qt::Key_Escape);

        // Nothing matches; ? after other text is text.
        type("zzz?");
        QVERIFY(help->property("opened").toBool());
        QCOMPARE(field->property("text").toString(), QString("zzz?"));
        QVERIFY(shortcutKeys(ui.root).isEmpty());
        auto *nothing = named(ui.root, "shortcutsNoMatch");
        QVERIFY(nothing->isVisible() && inViewport(nothing, ui.root));

        // Closed with a filter, by a press outside, it opens without one.
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, QPoint(4, 4));
        QTRY_VERIFY(!help->property("visible").toBool());
        open();
        QCOMPARE(shortcutKeys(ui.root), all);
        QVERIFY(!nothing->isVisible());
        QVERIFY(field->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Tab); // nothing else takes the keyboard
        QVERIFY(field->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // In the smallest window the list scrolls inside the panel, by keyboard, to its last row.
    void shortcutsPanelScrollsInTheSmallestWindow() {
        UiHarness ui;
        QVERIFY(ui.init("shortcuts-small", "en", false, seedMultiYearCatalog));
        const QSize smallest(ui.window->minimumWidth(), ui.window->minimumHeight());
        ui.window->resize(smallest);
        QTRY_COMPARE(ui.window->size(), smallest);
        settle(ui.window);
        pressChar(ui.window, '?');
        auto *help = ui.window->findChild<QObject *>("help");
        QTRY_VERIFY(help->property("opened").toBool());
        settle(ui.window);
        QVERIFY(help->property("y").toReal() >= 0);
        QVERIFY(help->property("y").toReal() + help->property("height").toReal() <= ui.root->height());
        auto *scroll = named(ui.root, "helpScroll");
        QVERIFY(scroll->property("contentHeight").toReal() > scroll->height() + 80);
        const auto rows = allNamed(ui.root, "shortcutRow");
        QCOMPARE(rows.last()->property("keys").toString(), QString("Q"));
        const auto y = [&] { return scroll->property("contentY").toReal(); };
        const qreal end = scroll->property("contentHeight").toReal() - scroll->height();
        QVERIFY(!inViewport(rows.last(), scroll));
        pressKey(ui.window, Qt::Key_Down);
        const qreal step = y();
        QVERIFY(step > 0);
        pressKey(ui.window, Qt::Key_Up);
        QCOMPARE(y(), 0.0);
        pressKey(ui.window, Qt::Key_PageDown);
        QVERIFY(y() > step);
        for (int i = 0; i < 20; ++i)
            pressKey(ui.window, Qt::Key_PageDown);
        QCOMPARE(y(), end);
        QVERIFY(inViewport(rows.last(), scroll));
        for (int i = 0; i < 20; ++i)
            pressKey(ui.window, Qt::Key_PageUp);
        QCOMPARE(y(), 0.0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A filter keeps the panel where the whole list put it. A window made narrower meanwhile
    // (a tiling desktop does that) stacks the matches in fewer columns: taller than that list
    // was, and still inside the window.
    void shortcutsPanelStaysInsideAWindowMadeNarrower() {
        UiHarness ui;
        QVERIFY(ui.init("shortcuts-narrower", "en", false, seedMultiYearCatalog));
        ui.window->resize(1280, 1000); // tall: the whole list in three columns leaves room below
        QTRY_COMPARE(ui.window->size(), QSize(1280, 1000));
        settle(ui.window);
        pressChar(ui.window, '?');
        auto *help = ui.window->findChild<QObject *>("help");
        QTRY_VERIFY(help->property("opened").toBool());
        settle(ui.window);
        const QStringList all = shortcutKeys(ui.root);
        pressChar(ui.window, ' '); // a filter that every shortcut passes
        settle(ui.window);
        QCOMPARE(named(ui.root, "shortcutFilter")->property("text").toString(), QString(" "));
        QCOMPARE(shortcutKeys(ui.root), all);
        const qreal wide = help->property("height").toReal();
        const QSize narrow(ui.window->minimumWidth(), 1000);
        ui.window->resize(narrow);
        QTRY_COMPARE(ui.root->width(), qreal(narrow.width()));
        settle(ui.window);
        QVERIFY(help->property("height").toReal() > wide); // the case this is about
        QVERIFY(help->property("y").toReal() >= 0);
        QVERIFY(help->property("y").toReal() + help->property("height").toReal() <= ui.root->height());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The heading for where the user is stands out: Select with photos selected, the
    // viewer's while it is open, otherwise none.
    void shortcutsPanelMarksWhereYouAre() {
        UiHarness ui;
        QVERIFY(ui.init("shortcuts-where", "en", false, seedMultiYearCatalog));
        auto *help = ui.window->findChild<QObject *>("help");
        const auto marked = [&] {
            QStringList ids;
            pressChar(ui.window, '?');
            if (!QTest::qWaitFor([&] { return help->property("opened").toBool(); }))
                return QStringList{"not opened"};
            for (const char *id : {"move", "views", "select", "photos", "viewer", "search", "chitra"})
                if (named(named(ui.root, QString("shortcutGroup_") + id), "shortcutHeading")->property("color").value<QColor>()
                    == ui.theme->property("accent").value<QColor>())
                    ids << id;
            pressKey(ui.window, Qt::Key_Escape);
            if (!QTest::qWaitFor([&] { return !help->property("visible").toBool(); }))
                return QStringList{"not closed"};
            return ids;
        };
        QCOMPARE(marked(), QStringList());
        pressChar(ui.window, 'X');
        QCOMPARE(ui.backend->selectedCount(), 1);
        QCOMPARE(marked(), QStringList{"select"});
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(marked(), QStringList{"viewer"});
        QVERIFY(ui.backend->viewerOpen()); // Esc closed the panel only
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Rows for iCloud writes follow what the sidecar can do; Shift+L needs a Shared Library.
    void shortcutsPanelListsOnlyWhatWorks() {
        const auto seed = [](const QString &dataDir, const QString &rootDir) {
            return seedInfoCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id = 'info-0';");
        };
        const auto listed = [](UiHarness &ui, const QStringList &wanted) {
            pressChar(ui.window, '?');
            auto *help = ui.window->findChild<QObject *>("help");
            QStringList found;
            if (!QTest::qWaitFor([&] { return help->property("opened").toBool(); }))
                return QStringList{"not opened"};
            const QStringList keys = shortcutKeys(ui.root);
            for (const QString &key : wanted)
                if (keys.contains(key))
                    found << key;
            return found;
        };
        const QStringList favorite{"F"}, remove{"Del / Backspace"}, upload{"Ctrl+Shift+I", "Ctrl+V", "Ctrl+Z"};
        const QStringList all = favorite + remove + upload + QStringList{"Shift+L"};
        const auto sidecar = [](UiHarness &ui, const char *name) {
            const QString script = ui.dir.filePath("sidecar.py");
            return QFile::copy(sourcePath("tests/") + name, script)
                    && QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner)
                ? script : QString();
        };
        {
            UiHarness ui; // no sidecar, one library
            QVERIFY(ui.init("shortcuts-readonly", "en", false, seedInfoCatalog));
            QVERIFY(!ui.backend->hasSharedLibrary());
            QCOMPARE(listed(ui, all), QStringList());
        }
        {
            // Everything on at once is the longest list: it still fits a normal window.
            UiHarness ui;
            const QString script = sidecar(ui, "favorite_sidecar.py");
            QFile file(script);
            QVERIFY(file.open(QIODevice::ReadOnly));
            QByteArray code = file.readAll();
            file.close();
            QVERIFY(code.contains("\"canDelete\": enabled"));
            code.replace("\"canDelete\": enabled", "\"canDelete\": enabled, \"canUpload\": enabled");
            QVERIFY(writeFile(script, code));
            QVERIFY(ui.init("shortcuts-all", "en", false, seed, script, true));
            ui.window->resize(1280, 800);
            QTRY_COMPARE(ui.root->width(), 1280.0);
            QTRY_VERIFY(ui.backend->canUpload() && ui.backend->canDelete() && ui.backend->hasSharedLibrary());
            QCOMPARE(listed(ui, all), all);
            settle(ui.window);
            auto *scroll = named(ui.root, "helpScroll");
            QVERIFY2(scroll->property("contentHeight").toReal() <= scroll->height() + 0.5,
                     qPrintable(QString("%1 in %2").arg(scroll->property("contentHeight").toReal()).arg(scroll->height())));
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
        {
            UiHarness ui;
            const QString script = sidecar(ui, "favorite_sidecar.py");
            QVERIFY(!script.isEmpty());
            QVERIFY(ui.init("shortcuts-favorite", "en", false, seed, script, true));
            QTRY_VERIFY(ui.backend->canFavorite() && ui.backend->hasSharedLibrary());
            QCOMPARE(listed(ui, all), favorite + remove + QStringList{"Shift+L"});
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
        {
            UiHarness ui;
            const QString script = sidecar(ui, "upload_sidecar.py");
            QVERIFY(!script.isEmpty());
            qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
            QVERIFY(ui.init("shortcuts-upload", "en", false, {}, script, true));
            QTRY_VERIFY(ui.backend->canUpload());
            QCOMPARE(listed(ui, all), upload);
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    // Arabic: columns from the right, keys right of their text, nothing overlapping; a chord
    // still reads left to right.
    void shortcutsPanelMirrorsInArabic() {
        UiHarness ui;
        QVERIFY(ui.init("shortcuts-ar", "ar", true, seedMultiYearCatalog));
        ui.window->resize(1280, 800);
        QTRY_COMPARE(ui.root->width(), 1280.0);
        settle(ui.window);
        pressChar(ui.window, '?');
        auto *help = ui.window->findChild<QObject *>("help");
        QTRY_VERIFY(help->property("opened").toBool());
        settle(ui.window);
        const auto left = [](QQuickItem *item) { return item->mapToScene(QPointF()).x(); };
        const auto right = [](QQuickItem *item) { return item->mapToScene(QPointF(item->width(), 0)).x(); };
        QVERIFY(left(named(ui.root, "shortcutGroup_move")) > left(named(ui.root, "shortcutGroup_select")));
        QVERIFY(left(named(ui.root, "shortcutGroup_select")) > left(named(ui.root, "shortcutGroup_viewer")));
        const auto rows = allNamed(ui.root, "shortcutRow");
        QVERIFY(rows.size() > 30);
        for (QQuickItem *row : rows) {
            const QString keys = row->property("keys").toString();
            auto *action = named(row, "shortcutAction");
            const auto caps = allNamed(row, "keyCap");
            QVERIFY2(!caps.isEmpty(), qPrintable(keys));
            for (QQuickItem *cap : caps)
                QVERIFY2(left(cap) >= right(action) && right(cap) <= right(row) + 0.5, qPrintable(keys));
            QVERIFY2(qAbs(right(caps.first()->parentItem()) - right(row)) <= 0.5, qPrintable(keys)); // from the edge
            if (keys == "Ctrl+G")
                QVERIFY(left(caps.at(0)) < left(caps.at(1)));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // diagnostics.record (recorder.h): a real click, a photo opened and ! all reach the
    // recording, ! says so in one line, and its row joins the shortcuts.
    void recordingKeepsClicksPhotosAndMarks() {
        const TestRecording recording;
        const QString &dir = recording.dir;
        UiHarness ui;
        QVERIFY(ui.init("recording", "en", false,
                        [](const QString &data, const QString &root) { return seedSelectable(data, root, 3); }));
        QVERIFY(ui.backend->recording());

        click(ui.window, named(ui.root, "navRecent"));
        QTRY_COMPARE(ui.backend->activeView(), QString("recent"));

        ui.backend->openViewerForKeys({"icloud|sel-001"});
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_COMPARE(named(ui.root, "viewerImage")->property("status").toInt(), 1); // Ready
        // An ordinary photo: the Live Photo's press-and-hold area is there, but disabled.
        QVERIFY(!named(ui.root, "viewerLiveHoldArea")->property("enabled").toBool()); // MouseArea's own
        click(ui.window, named(ui.root, "viewerImage"));
        QVERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        pressChar(ui.window, '?');
        auto *help = ui.window->findChild<QObject *>("help");
        QTRY_VERIFY(help->property("opened").toBool());
        settle(ui.window);
        QCOMPARE(shortcutKeys(named(ui.root, "shortcutGroup_chitra")), QStringList({"Ctrl+,", "D", "!", "?", "Q"}));
        pressChar(ui.window, '?');
        QTRY_VERIFY(!help->property("visible").toBool()); // a closing popup still holds the keys

        pressChar(ui.window, '!');
        QTRY_COMPARE(ui.backend->noticeMessage(), QString("Marked. What just happened is kept for review."));
        QTRY_VERIFY(named(ui.root, "noticeToast")->isVisible());
        // The mark wrote the ring out.
        const auto lines = [&] {
            QList<QJsonObject> out;
            QDir d(dir);
            for (const QString &name : d.entryList({"*.jsonl"}, QDir::Files, QDir::Name)) {
                QFile f(d.filePath(name));
                if (!f.open(QIODevice::ReadOnly))
                    continue;
                for (const QByteArray &line : f.readAll().split('\n'))
                    if (!line.isEmpty())
                        out << QJsonDocument::fromJson(line).object();
            }
            return out;
        };
        const auto count = [&](const QString &ev) {
            int n = 0;
            for (const QJsonObject &o : lines())
                n += o.value("ev").toString() == ev;
            return n;
        };
        QTRY_COMPARE(count("mark"), 1);

        chitra::rec::finish();
        bool clicked = false, imaged = false, keyed = false, viewerClicked = false;
        QStringList milestones, inputs;
        for (const QJsonObject &o : lines()) {
            const QString ev = o.value("ev").toString();
            if (ev == "input")
                inputs << o.value("kind").toString() + " " + o.value("target").toString();
            if (ev == "input" && o.value("kind").toString() == "click"
                && !o.value("target").toString().endsWith("navRecent")) { // the click in the viewer
                QVERIFY2(!o.value("target").toString().endsWith("viewerLiveHoldArea"),
                         qPrintable(o.value("target").toString()));
                viewerClicked = true;
            }
            if (ev == "input" && o.value("kind").toString() == "click"
                && o.value("target").toString().endsWith("navRecent")) {
                QVERIFY2(o.value("frame_ms").isDouble(), qPrintable(QJsonDocument(o).toJson()));
                clicked = true;
            } else if (ev == "input" && o.value("kind").toString() == "key" && o.value("key").toString() == "!") {
                keyed = true;
            } else if (ev == "image" && o.value("asset").toString() == "icloud|sel-001"
                       && o.value("tier").toString() == "display") {
                QCOMPARE(o.value("ok").toBool(), true);
                QCOMPARE(o.value("from").toString(), QString("disk"));
                QVERIFY(o.value("w").toInt() > 0);
                imaged = true;
            } else if (ev == "milestone") {
                milestones << o.value("name").toString();
            }
        }
        QVERIFY2(clicked && keyed && viewerClicked, qPrintable(inputs.join(", ")));
        QVERIFY(imaged);
        QVERIFY2(milestones.contains("qml_loaded") && milestones.contains("first_frame")
                     && milestones.contains("catalog_ready"),
                 qPrintable(milestones.join(',')));
        QCOMPARE(count("notice"), 1);
        QCOMPARE(count("quit"), 1);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A click is timed from its release, or its press where that drew something: never with
    // the time the button was held. A sidebar row acts on release.
    void recordingLeavesTheHoldOutOfAClick() {
        const TestRecording recording;
        UiHarness ui;
        QVERIFY(ui.init("recording-hold", "en", false,
                        [](const QString &data, const QString &root) { return seedSelectable(data, root, 3); }));
        settle(ui.window);
        auto *row = named(ui.root, "navRecent");
        const QPoint at = row->mapToScene(QPointF(row->width() / 2, row->height() / 2)).toPoint();
        QTest::mouseMove(ui.window, at);
        // The press must draw nothing, as on a real idle window: wait for startup's frames to end.
        int frames = 0;
        const auto counting = connect(ui.window, &QQuickWindow::frameSwapped, ui.window, [&] { ++frames; });
        QTRY_VERIFY((frames = 0, QTest::qWait(200), frames == 0));
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        QTest::qWait(400);
        QTest::keyClick(ui.window, Qt::Key_F13); // a key during the hold leaves the press waiting
        QTest::qWait(400);
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        QTRY_COMPARE(ui.backend->activeView(), QString("recent"));
        settle(ui.window);
        QObject::disconnect(counting);
        // A double-click is one line for each of its two releases, not one more for its DblClick.
        QTest::mouseDClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        chitra::rec::finish();

        QList<QJsonObject> clicks;
        QDir d(recording.dir);
        for (const QString &name : d.entryList({"*.jsonl"}, QDir::Files, QDir::Name)) {
            QFile f(d.filePath(name));
            QVERIFY(f.open(QIODevice::ReadOnly));
            for (const QByteArray &line : f.readAll().split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("ev").toString() == "input")
                    clicks << o;
            }
        }
        QStringList kinds;
        for (const QJsonObject &o : std::as_const(clicks))
            kinds << o.value("kind").toString();
        QCOMPARE(kinds, QStringList({"key", "click", "click", "dblclick"}));
        const QJsonObject held = clicks.at(1);
        QVERIFY(held.value("target").toString().endsWith("navRecent"));
        const QByteArray line = QJsonDocument(held).toJson(QJsonDocument::Compact);
        QVERIFY2(held.value("frame_ms").isDouble(), line.constData());
        QVERIFY2(held.value("frame_ms").toDouble() < 500, line.constData()); // the hold: 800
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // ! marks with a dialog open (Preferences here), and types itself into a text field.
    void recordingMarksInDialogsButNotInFields() {
        const TestRecording recording;
        const QString &dir = recording.dir;
        UiHarness ui;
        QVERIFY(ui.init("recording-dialogs", "en", false,
                        [](const QString &data, const QString &root) { return seedSelectable(data, root, 3); }));
        QVERIFY(ui.backend->recording());
        const auto marks = [&] {
            int n = 0;
            QDir d(dir);
            for (const QString &name : d.entryList({"*.jsonl"}, QDir::Files)) {
                QFile f(d.filePath(name));
                if (f.open(QIODevice::ReadOnly))
                    n += f.readAll().count("\"ev\":\"mark\"");
            }
            return n;
        };

        auto *preferences = ui.window->findChild<QObject *>("preferencesDialog");
        QVERIFY(preferences && QMetaObject::invokeMethod(preferences, "open"));
        QTRY_VERIFY(preferences->property("opened").toBool());
        settle(ui.window);
        pressChar(ui.window, '!');
        QTRY_COMPARE(marks(), 1); // a mark writes the record out
        QVERIFY(preferences->property("opened").toBool());
        QVERIFY(QMetaObject::invokeMethod(preferences, "close"));
        QTRY_VERIFY(!preferences->property("visible").toBool());

        pressChar(ui.window, '/');
        auto *search = named(ui.root, "searchInput");
        QTRY_VERIFY(search && search->hasActiveFocus());
        typeText(ui.window, "a!");
        QCOMPARE(search->property("text").toString(), QString("a!"));
        chitra::rec::finish(); // writes out everything
        QCOMPARE(marks(), 1);
    }

    // The real probe: a slow pass of the event loop is a busy line, and a scroll's frames a
    // frames line, from the window's own frameSwapped.
    void recordingHearsBusyLoopsAndFrames() {
        const TestRecording recording;
        const QString &dir = recording.dir;
        UiHarness ui;
        QVERIFY(ui.init("recording-probe", "en", false, seedMultiYearCatalog));
        QVERIFY(ui.backend->recording());
        const auto lines = [&](const QString &ev) {
            QList<QJsonObject> out;
            QDir d(dir);
            for (const QString &name : d.entryList({"*.jsonl"}, QDir::Files)) {
                QFile f(d.filePath(name));
                if (!f.open(QIODevice::ReadOnly))
                    continue;
                for (const QByteArray &line : f.readAll().split('\n')) {
                    const QJsonObject o = QJsonDocument::fromJson(line).object();
                    if (o.value("ev").toString() == ev)
                        out << o;
                }
            }
            return out;
        };

        // A callback that holds the GUI thread for 40 ms, in a loop that waits between passes
        // as the app's does (qWait() never waits, so a pass never ends there).
        const auto spin = [](int ms) {
            QEventLoop loop;
            QTimer::singleShot(ms, &loop, &QEventLoop::quit);
            loop.exec();
        };
        spin(100); // the passes before end
        bool ran = false;
        QMetaObject::invokeMethod(qApp, [&ran] {
            QElapsedTimer held;
            held.start();
            while (held.elapsed() < 40) {
            }
            ran = true;
        }, Qt::QueuedConnection);
        spin(100);
        QVERIFY(ran);
        chitra::rec::flushSoon("test");
        const auto slow = [&] {
            for (const QJsonObject &o : lines("busy")) {
                if (o.value("ms").toDouble() >= 30)
                    return true;
            }
            return false;
        };
        QTRY_VERIFY(slow());

        // A scroll: its frames are a burst, written once the next frame after a pause ends it.
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QSignalSpy swapped(ui.window, &QQuickWindow::frameSwapped);
        // Set on the render thread: shared with the connection, which a late frame may still
        // be calling when this test returns, and disconnected when it does.
        struct Clock {
            QElapsedTimer clock;
            std::atomic<qint64> lastFrame{0};
            qint64 sinceLastFrame() const { return clock.elapsed() - lastFrame; }
        };
        const auto frameClock = std::make_shared<Clock>();
        frameClock->clock.start();
        const QMetaObject::Connection watch = connect(
            ui.window, &QQuickWindow::frameSwapped, this,
            [frameClock] { frameClock->lastFrame = frameClock->clock.elapsed(); }, Qt::DirectConnection);
        const auto unwatch = qScopeGuard([watch] { QObject::disconnect(watch); });
        for (int i = 0; i < 4; ++i) {
            wheel(ui.window, grid, -360);
            QTest::qWait(30);
        }
        QTRY_VERIFY(!grid->property("moving").toBool());
        QVERIFY2(swapped.size() >= 3, qPrintable(QString::number(swapped.size())));
        // The pause: no frame for 300 ms (thumbnails fade in after a scroll). Then one more.
        QTRY_VERIFY_WITH_TIMEOUT(frameClock->sinceLastFrame() > 300, 10000);
        ui.window->update();
        QVERIFY(swapped.wait(2000));
        chitra::rec::finish();
        const auto frames = lines("frames");
        QVERIFY(!frames.isEmpty());
        QVERIFY2(frames.last().value("n").toInt() >= 3, qPrintable(QJsonDocument(frames.last()).toJson()));
        QVERIFY(frames.last().value("hz").toDouble() > 0);
    }

    // Off (the default): ! does nothing and nothing is written.
    void recordingOffMarksNothing() {
        QTemporaryDir recording;
        const QString dir = QDir(recording.path()).filePath("rec");
        qunsetenv("CHITRA_RECORD");
        qputenv("CHITRA_RECORD_DIR", dir.toUtf8());
        const auto unset = qScopeGuard([] { qunsetenv("CHITRA_RECORD_DIR"); });
        UiHarness ui;
        QVERIFY(ui.init("recording-off", "en", false,
                        [](const QString &data, const QString &root) { return seedSelectable(data, root, 3); }));
        QVERIFY(!ui.backend->recording());
        pressChar(ui.window, '!');
        QCoreApplication::processEvents();
        QCOMPARE(ui.backend->noticeMessage(), QString());
        QVERIFY(!QFileInfo::exists(dir));
    }
};

CHITRA_TEST_CLASS_IN_PARTS(AppUiTests, 2)

#include "ui_tests_app.moc"
