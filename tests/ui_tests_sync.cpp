// Click-through UI tests: sync. Run with `chitra_ui_tests SyncUiTests [testFunction...]`.
#include "ui_test_support.h"
#include "recorder.h"
#include "recordprobe.h"
#include "uploadcontroller.h"

class SyncUiTests : public UiTestBase {
    Q_OBJECT

private slots:
    void signInActionsWaitForAuth_data() { scrubberViewportAndReflow_data(); }

    // Keep the session check pending across rendered frames. Tests that only waited
    // for authenticated missed the sign-in flash during startup and reconnection.
    void signInActionsWaitForAuth() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        for (bool cachedLibrary : {false, true}) {
            QTemporaryDir script;
            QVERIFY(syncStatusState(script.path(), "resuming", "idle"));
            UiHarness ui;
            QVERIFY(ui.init("auth-startup-" + QString::fromLatin1(QTest::currentDataTag())
                                + (cachedLibrary ? "-cached" : "-empty"), language, light,
                            cachedLibrary ? seedCachedICloudPhotos
                                          : std::function<bool(const QString &, const QString &)>(),
                            syncStatusSidecar(script.path()), true));
            QTRY_COMPARE(ui.backend->authState(), QString("resuming"));
            auto *sidebar = named(ui.root, "sidebarSignInButton");
            auto *empty = named(ui.root, "emptySignInButton");
            auto *hint = named(ui.root, "emptyHint");
            auto *demo = named(ui.root, "emptyDemoButton");
            QVERIFY(sidebar && empty && hint && demo);
            settle(ui.window);
            QVERIFY(!sidebar->isVisible());
            QVERIFY(!empty->isVisible());
            QVERIFY(!hint->isVisible());
            QVERIFY(!demo->isVisible());
            QVERIFY(!named(ui.root, "demoBanner")->isVisible());
            QVERIFY(ui.snapshot("resuming"));
            if (cachedLibrary) {
                QTRY_VERIFY(ui.visibleTile("icloud|cloud-0"));
                ui.verifyTileRenderedColor("icloud|cloud-0", isBluePixel,
                                           "cached browsing survives the session check");
            }

            for (const QString &state : {QString("needs_login"), QString("session_expired"),
                                         QString("needs_2fa"), QString("offline"),
                                         QString("clearing_library"), QString("authenticated")}) {
                QVERIFY(syncStatusState(script.path(), state, "idle"));
                ui.backend->retryAuth();
                QTRY_COMPARE(ui.backend->authState(), state);
                settle(ui.window);
                const bool needsInput = state != "authenticated" && state != "clearing_library";
                QCOMPARE(sidebar->isVisible(), needsInput);
                QCOMPARE(empty->isVisible(), needsInput && !cachedLibrary);
                QCOMPARE(hint->isVisible(), needsInput && !cachedLibrary);
                // The sample library is offered only on the signed-out start screen (#178).
                QCOMPARE(demo->isVisible(), state == "needs_login" && !cachedLibrary);
                if (state == "needs_login" && !cachedLibrary) {
                    QSignalSpy relaunch(ui.backend.get(), &chitra::Backend::relaunchRequested);
                    demo->forceActiveFocus(Qt::TabFocusReason);
                    pressKey(ui.window, Qt::Key_Return);
                    QTRY_COMPARE(relaunch.count(), 1);
                    QCOMPARE(relaunch.takeFirst().at(0).toStringList(), QStringList{"--demo"});
                }
                if (state == "needs_login") {
                    click(ui.window, sidebar);
                    auto *dialog = ui.window->findChild<QObject *>("signInDialog");
                    QVERIFY(dialog);
                    QTRY_VERIFY(dialog->property("opened").toBool());
                    pressKey(ui.window, Qt::Key_Escape);
                    QTRY_VERIFY(!dialog->property("opened").toBool());
                }
                if (state == "needs_2fa") {
                    auto *dialog = ui.window->findChild<QObject *>("twoFactorDialog");
                    QVERIFY(dialog);
                    QTRY_VERIFY(dialog->property("opened").toBool());
                    pressKey(ui.window, Qt::Key_Escape);
                    QTRY_VERIFY(!dialog->property("opened").toBool());
                }
            }
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    void demoModeShowsSamplesReadOnly_data() { scrubberViewportAndReflow_data(); }

    // #178: the sample library opens with its photos, offers no iCloud writes and no sign-in
    // inside the demo, and its one way out relaunches normal Chitra, never the demo again.
    void demoModeShowsSamplesReadOnly() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const QString sample = chitra::demo::findSampleLibrary(QCoreApplication::applicationDirPath());
        QVERIFY2(!sample.isEmpty(), "build/demo is missing: build the chitra_demo target");
        UiHarness ui;
        ui.demo = true;
        QVERIFY(ui.init("demo-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        [&](const QString &dataDir, const QString &rootDir) {
                            return chitra::demo::installSampleLibrary(sample, dataDir,
                                                                      QDir(rootDir).filePath("cache"), nullptr);
                        }));

        // The two newest photos and their files, straight from the sample catalog.
        QVector<QPair<QString, QString>> newest;
        {
            sqlite3 *db = nullptr;
            QCOMPARE(sqlite3_open_v2(QDir(ui.dir.filePath("data")).filePath("catalog.db").toUtf8().constData(),
                                     &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            QCOMPARE(sqlite3_prepare_v2(db, "SELECT a.asset_id, c.rel_path FROM assets a JOIN cache_entries c "
                                            "ON c.cache_key = 'icloud|' || a.asset_id AND c.tier = 'display' "
                                            "ORDER BY a.capture_epoch_ms DESC LIMIT 2", -1, &stmt, nullptr), SQLITE_OK);
            while (sqlite3_step(stmt) == SQLITE_ROW)
                newest.append({QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0))),
                               ui.dir.filePath("cache/" + QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1))))});
            sqlite3_finalize(stmt);
            sqlite3_close(db);
        }
        QCOMPARE(newest.size(), 2);

        auto *banner = named(ui.root, "demoBanner");
        auto *leave = named(ui.root, "demoSignInButton");
        QVERIFY(banner && leave);
        settle(ui.window);
        QVERIFY(banner->isVisible() && leave->isVisible());
        QVERIFY(!named(ui.root, "sidebarSignInButton")->isVisible());
        QVERIFY(named(ui.root, "applicationMenuButton")->isVisible());
        QVERIFY(!named(ui.root, "syncStatusButton")->isVisible());
        QVERIFY(!named(ui.root, "syncPauseButton")->isVisible());
        QVERIFY(!named(ui.root, "emptyState")->isVisible());
        // The banner pushes the grid down; it never covers photos.
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid->mapToScene(QPointF(0, 0)).y() >= banner->height());

        // Pixels: the newest tile shows its sample photo, not another one or a placeholder.
        const QString key = "icloud|" + newest.at(0).first;
        ui.verifyTileRenderedColor(key, [](const QColor &) { return true; }, "sample photo loaded");
        const auto tileDifference = [&](const QString &file) {
            QQuickItem *tile = ui.visibleTile(key);
            const QImage frame = grabScene(ui.window);
            const QRect area = tile->mapRectToScene(QRectF(0, 0, tile->width(), tile->height())).toAlignedRect();
            const QImage rendered = frame.copy(QRect(area.topLeft() * frame.devicePixelRatio(),
                                                     area.size() * frame.devicePixelRatio()))
                                        .scaled(8, 8, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                                        .convertToFormat(QImage::Format_RGB32);
            QImage source(file);
            const QSize crop = QSizeF(area.size()).scaled(source.size(), Qt::KeepAspectRatio).toSize();
            source = source.copy(QRect(QPoint((source.width() - crop.width()) / 2, (source.height() - crop.height()) / 2), crop))
                         .scaled(8, 8, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                         .convertToFormat(QImage::Format_RGB32);
            double sum = 0;
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    const QColor a = rendered.pixelColor(x, y), b = source.pixelColor(x, y);
                    sum += std::abs(a.red() - b.red()) + std::abs(a.green() - b.green()) + std::abs(a.blue() - b.blue());
                }
            return sum / (64 * 3);
        };
        const double own = tileDifference(newest.at(0).second);
        const double other = tileDifference(newest.at(1).second);
        QVERIFY2(own < 30 && own < other,
                 qPrintable(QStringLiteral("tile vs its photo %1, vs another photo %2").arg(own).arg(other)));
        QVERIFY(ui.snapshot("grid"));

        // Read-only: no favorite, delete or import anywhere, in the grid or the viewer.
        QVERIFY(!ui.backend->canFavorite() && !ui.backend->canDelete() && !ui.backend->canHide()
                && !ui.backend->canUpload() && !ui.backend->canAlbums());
        click(ui.window, ui.visibleTile(key));
        QVERIFY(!ui.backend->favoriteTarget().value("available").toBool());
        QVERIFY(!ui.backend->deleteTarget().value("available").toBool());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), newest.at(0).first);
        settle(ui.window);
        QVERIFY(!named(ui.root, "viewerFavoriteButton")->isVisible());
        QVERIFY(banner->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // Ctrl+Shift+S hands out the bundled original, byte for byte, without a network.
        const QString exported = ui.dir.filePath("exported.jpg");
        ui.picker.enqueueSaveFile(exported);
        QTest::keyClick(ui.window, Qt::Key_S, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(QFileInfo(exported).size() > 0);
        {
            QFile a(exported), b(newest.at(0).second);
            QVERIFY(a.open(QIODevice::ReadOnly) && b.open(QIODevice::ReadOnly));
            QCOMPARE(a.readAll(), b.readAll());
        }

        // The video and a Live Photo play their bundled clips.
        const auto keyWhere = [&](const char *where) {
            sqlite3 *db = nullptr;
            sqlite3_open_v2(QDir(ui.dir.filePath("data")).filePath("catalog.db").toUtf8().constData(),
                            &db, SQLITE_OPEN_READONLY, nullptr);
            sqlite3_stmt *stmt = nullptr;
            sqlite3_prepare_v2(db, QByteArray("SELECT asset_id FROM assets WHERE ") + where + " LIMIT 1", -1, &stmt, nullptr);
            const QString id = sqlite3_step(stmt) == SQLITE_ROW
                ? QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0))) : QString();
            sqlite3_finalize(stmt);
            sqlite3_close(db);
            return "icloud|" + id;
        };
        ui.backend->openViewerForKeys({keyWhere("media_kinds & 1")});
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_VERIFY(ui.backend->viewerMediaUrl().contains("/cache/demo/"));
        QQuickItem *player = nullptr;
        QTRY_VERIFY((player = named(ui.root, "videoPlayerView")) != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(player->property("durationMs").toInt() > 0, 5000);
        QVERIFY(!player->property("hasError").toBool());
        QVERIFY(ui.backend->viewerMediaError().isEmpty());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        ui.backend->openViewerForKeys({keyWhere("is_live_photo = 1")});
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTest::keyClick(ui.window, Qt::Key_Space, Qt::ShiftModifier);
        QTRY_VERIFY(ui.backend->viewerLivePlaying());
        QTRY_VERIFY((player = named(ui.root, "videoPlayerView")) != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(player->property("durationMs").toInt() > 0, 5000);
        QVERIFY(!player->property("hasError").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerLivePlaying(), 8000);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // The sample media can't be downloaded again, so nothing clears it.
        pressKey(ui.window, Qt::Key_D);
        auto *diagnostics = ui.window->findChild<QObject *>("debugDialog");
        QTRY_VERIFY(diagnostics && diagnostics->property("opened").toBool());
        settle(ui.window);
        QVERIFY(!named(ui.root, "clearCacheButton")->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!diagnostics->property("opened").toBool());
        ui.backend->clearOriginalsCache();
        QTest::qWait(200);
        QVERIFY(QFileInfo::exists(newest.at(0).second));
        QCOMPARE(QDir(ui.dir.filePath("cache/demo")).entryList(QDir::Files).size(), 54);

        // Nothing to refresh or pause: R and Shift+R start nothing, and the
        // shortcuts overlay doesn't list them.
        settle(ui.window);
        const QStringList logBefore = ui.backend->debugLogs();
        pressKey(ui.window, Qt::Key_R);
        pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
        QTest::qWait(100);
        QCOMPARE(ui.backend->debugLogs(), logBefore);
        QVERIFY(!ui.backend->syncPaused());
        ui.backend->refreshNow();
        ui.backend->toggleSyncPaused();
        QCOMPARE(ui.backend->debugLogs(), logBefore);
        QVERIFY(!ui.backend->syncPaused());
        auto *help = ui.window->findChild<QObject *>("help");
        QVERIFY(help);
        QTest::keyClick(ui.window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        const QStringList keys = shortcutKeys(ui.root);
        QVERIFY2(keys.contains("P") && !keys.contains("R") && !keys.contains("Shift+R"), qPrintable(keys.join(", ")));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        // With the sidebar hidden, its button sits below the banner, level with the headers.
        ui.window->setProperty("sidebarOpen", false);
        auto *showSidebar = named(ui.root, "showSidebarButton");
        QTRY_VERIFY(showSidebar->isVisible());
        settle(ui.window);
        QVERIFY(showSidebar->mapToScene(QPointF(0, 0)).y() >= banner->mapToScene(QPointF(0, banner->height())).y());
        ui.window->setProperty("sidebarOpen", true);
        QTRY_VERIFY(!showSidebar->isVisible());

        // The way out, by keyboard: normal Chitra at its sign-in dialog, without --demo.
        QSignalSpy relaunch(ui.backend.get(), &chitra::Backend::relaunchRequested);
        leave->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(relaunch.count(), 1);
        const QStringList args = relaunch.takeFirst().at(0).toStringList();
        QCOMPARE(args, QStringList{"--sign-in"});
        QVERIFY(!args.contains("--demo"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Relaunched from the demo's Sign in to iCloud: the dialog opens once the saved-session
    // check says sign-in is needed, and only that once.
    void signInOnStartOpensTheDialogOnce() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "resuming", "idle"));
        UiHarness ui;
        ui.openSignIn = true;
        QVERIFY(ui.init("sign-in-on-start", "en", false, {}, syncStatusSidecar(script.path()), true));
        auto *dialog = ui.window->findChild<QObject *>("signInDialog");
        QVERIFY(dialog);
        QTRY_COMPARE(ui.backend->authState(), QString("resuming"));
        QVERIFY(!dialog->property("opened").toBool());
        QVERIFY(syncStatusState(script.path(), "needs_login", "idle"));
        ui.backend->retryAuth();
        QTRY_VERIFY(dialog->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QVERIFY(syncStatusState(script.path(), "session_expired", "idle"));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->authState(), QString("session_expired"));
        settle(ui.window);
        QVERIFY(!dialog->property("opened").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void signOutAsksAboutTheLibrary_data() { scrubberViewportAndReflow_data(); }

    // Sign Out is in the cloud's popover. It asks first, an absent-minded Return keeps the
    // library, and a library kept can still be removed later from the same place.
    void signOutAsksAboutTheLibrary() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("sign-out-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedICloudLibrary, signOutSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        auto *cloud = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        auto *dialog = ui.window->findChild<QObject *>("signOutDialog");
        QVERIFY(cloud && popup && dialog);
        auto *loader = dialog->findChild<QObject *>("signOutLoader");
        QVERIFY(loader);
        QVERIFY(!loader->property("item").value<QObject *>()); // costs nothing before first use

        // Mouse: the account, then Sign Out…; Escape and Cancel leave everything as it was.
        for (const bool escape : {true, false}) {
            click(ui.window, cloud);
            QTRY_VERIFY(popup->property("opened").toBool());
            auto *account = popup->findChild<QQuickItem *>("syncAccountLabel");
            QVERIFY(account && account->isVisible());
            QCOMPARE(account->property("text").toString(), QString("qa@example.com"));
            QVERIFY(!popup->findChild<QQuickItem *>("removeLibraryAction")->isVisible());
            if (escape) {
                QTest::qWait(250); // the popup's fade, for the picture
                QVERIFY(ui.snapshot("popover"));
            }
            click(ui.window, popup->findChild<QQuickItem *>("signOutAction"));
            QTRY_VERIFY(dialog->property("opened").toBool());
            auto *keep = named(ui.root, "keepLibraryChoice");
            QVERIFY(keep);
            QTRY_VERIFY(keep->hasActiveFocus());
            QVERIFY(keep->property("chosen").toBool());
            if (escape) {
                QVERIFY(ui.snapshot("dialog"));
                pressKey(ui.window, Qt::Key_Down); // the next time starts from Keep again
                QVERIFY(named(ui.root, "removeLibraryChoice")->property("chosen").toBool());
                pressKey(ui.window, Qt::Key_Escape);
            } else {
                click(ui.window, named(ui.root, "signOutCancelButton"));
            }
            QTRY_VERIFY(!dialog->property("visible").toBool());
            QCOMPARE(ui.backend->authState(), QString("authenticated"));
            QVERIFY(!cloud->hasActiveFocus()); // no ring after a mouse
        }

        // Keyboard: End reaches Sign Out, and Return on the dialog keeps the library.
        cloud->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(popup->findChild<QQuickItem *>("signOutAction")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "keepLibraryChoice")->hasActiveFocus());
        ui.notices.clear();
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        QTRY_COMPARE(sentToSignOutSidecar(script, "sign_out"), 1);
        QCOMPARE(ui.backend->totalCount(), 648);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        QCOMPARE(ui.notices, QStringList{QCoreApplication::translate(
                                 "chitra::Backend", "Signed out. Your library is still here to browse offline.")});

        // Later: Remove Library…, with Cancel as the default.
        for (const bool remove : {false, true}) {
            click(ui.window, cloud);
            QTRY_VERIFY(popup->property("opened").toBool());
            QVERIFY(!popup->findChild<QQuickItem *>("signOutAction")->isVisible());
            QVERIFY(!popup->findChild<QQuickItem *>("syncAccountLabel")->isVisible());
            click(ui.window, popup->findChild<QQuickItem *>("removeLibraryAction"));
            QTRY_VERIFY(dialog->property("opened").toBool());
            QVERIFY(!named(ui.root, "keepLibraryChoice")->isVisible());
            QTRY_VERIFY(named(ui.root, "signOutCancelButton")->hasActiveFocus());
            if (remove) {
                QVERIFY(ui.snapshot("remove-later"));
                click(ui.window, named(ui.root, "removeLibraryButton"));
            } else {
                pressKey(ui.window, Qt::Key_Return);
            }
            QTRY_VERIFY(!dialog->property("visible").toBool());
            QCOMPARE(ui.backend->authState(), QString(remove ? "clearing_library" : "needs_login"));
        }
        QTRY_COMPARE(sentToSignOutSidecar(script, "sign_out remove"), 1);
        QVERIFY(finishSignOutRemoval(script));
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        click(ui.window, cloud);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(!popup->findChild<QQuickItem *>("removeLibraryAction")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The way most people answer: with the mouse only, anywhere on the answer.
    void signOutAndRemoveWithTheMouse_data() {
        QTest::addColumn<QSize>("window");
        QTest::addColumn<QPointF>("spot");
        QTest::newRow("on its radio button") << QSize(1280, 900) << QPointF(0.04, 0.2);
        QTest::newRow("anywhere, in a small window") << QSize(720, 480) << QPointF(0.5, 0.5);
    }

    void signOutAndRemoveWithTheMouse() {
        QFETCH(QSize, window);
        QFETCH(QPointF, spot);
        QTemporaryDir script;
        UiHarness ui;
        QVERIFY(ui.init("sign-out-mouse", "en", false, seedICloudLibrary, signOutSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        ui.window->resize(window);
        QTRY_COMPARE(ui.root->size().toSize(), window);
        settle(ui.window);
        auto *dialog = ui.window->findChild<QObject *>("signOutDialog");
        click(ui.window, named(ui.root, "syncStatusButton"));
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QTRY_VERIFY(popup->property("opened").toBool());
        click(ui.window, popup->findChild<QQuickItem *>("signOutAction"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle(ui.window);
        auto *remove = named(ui.root, "removeLibraryChoice");
        const QPoint at = remove->mapToScene(QPointF(remove->width() * spot.x(), remove->height() * spot.y())).toPoint();
        QTest::mouseMove(ui.window, at);
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        QTRY_VERIFY(remove->property("chosen").toBool());
        click(ui.window, named(ui.root, "signOutConfirmButton"));
        QTRY_COMPARE(sentToSignOutSidecar(script, "sign_out") + sentToSignOutSidecar(script, "sign_out remove"), 1);
        QCOMPARE(sentToSignOutSidecar(script, "sign_out remove"), 1);
        QTRY_COMPARE(ui.backend->totalCount(), 0);
    }

    void signOutAndRemoveTheLibrary_data() {
        QTest::addColumn<bool>("failing");
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << false << "en" << false;
        QTest::newRow("light-ar-rtl") << false << "ar" << true;
        QTest::newRow("failing") << true << "en" << false;
    }

    // With uploads waiting, one of them pasted and so maybe the only copy, the dialog says what
    // each answer does to them. Removing hides the photos at once and ends on the start screen.
    void signOutAndRemoveTheLibrary() {
        QFETCH(bool, failing);
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const auto seed = [](const QString &dataDir, const QString &rootDir) {
            return seedICloudLibrary(dataDir, rootDir) && QDir(rootDir).mkpath("cache/originals/aa/bb")
                && writeFile(QDir(rootDir).filePath("cache/originals/aa/bb/photo.jpg"), QByteArray(3 * 1024 * 1024, 'x'))
                && execCatalog(dataDir, "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms)"
                                        " VALUES ('photo', 'original', 'originals/aa/bb/photo.jpg', 3145728, 1);")
                && execCatalog(dataDir, "INSERT INTO upload_queue (upload_id, path, state, created_ms) VALUES"
                                        " (1, '/nowhere/a.jpg', 'queued', 1), (2, '/nowhere/b.jpg', 'failed', 1), (3, '"
                                            + QDir(dataDir).filePath("pasted/Pasted image.png").toUtf8() + "', 'queued', 1);");
        };
        // An expired session can sign out too.
        QVERIFY(ui.init("sign-out-remove-" + QString::fromLatin1(QTest::currentDataTag()), language, light, seed,
                        signOutSidecar(script.path(), "session_expired"), true));
        QTRY_COMPARE(ui.backend->authState(), QString("session_expired"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        auto *uploads = ui.backend->property("uploads").value<QObject *>();
        QVERIFY(uploads);
        QTRY_COMPARE(uploads->property("pendingCount").toInt(), 2);
        QCOMPARE(uploads->property("pastedCount").toInt(), 1);

        auto *cloud = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        auto *dialog = ui.window->findChild<QObject *>("signOutDialog");
        ui.window->resize(720, 480); // the smallest window, with the most text
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        settle(ui.window);
        click(ui.window, cloud);
        QTRY_VERIFY(popup->property("opened").toBool());
        click(ui.window, popup->findChild<QQuickItem *>("signOutAction"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *keep = named(ui.root, "keepLibraryChoice");
        auto *remove = named(ui.root, "removeLibraryChoice");
        auto *confirm = named(ui.root, "signOutConfirmButton");
        QVERIFY(keep && remove && confirm);
        QCOMPARE(keep->property("warnings").toStringList().size(), 1);
        QCOMPARE(remove->property("warnings").toStringList().size(), 2);
        if (language == "en") {
            QVERIFY(keep->property("warnings").toStringList().at(0).startsWith("2 photos"));
            QVERIFY(remove->property("warnings").toStringList().at(0).startsWith("3 photos"));
            QVERIFY(remove->property("warnings").toStringList().at(1).startsWith("1 was pasted"));
        }
        const QRectF window = ui.root->boundingRect();
        auto *frame = qvariant_cast<QQuickItem *>(dialog->property("background"));
        QVERIFY(window.adjusted(20, 20, -20, -20).contains(frame->mapRectToItem(ui.root, frame->boundingRect())));

        QTRY_VERIFY(keep->hasActiveFocus());
        const QString plain = confirm->property("text").toString();
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(remove->hasActiveFocus());
        QVERIFY(confirm->property("text").toString() != plain);
        QVERIFY(ui.snapshot("dialog-minimum"));
        // Even where the dialog has to scroll, the answer chosen and the buttons are whole.
        const auto visibleIn = [&](QQuickItem *item, QQuickItem *area) {
            return area->mapRectToItem(ui.root, area->boundingRect()).adjusted(-1, -1, 1, 1)
                .contains(item->mapRectToItem(ui.root, item->boundingRect()));
        };
        QTRY_VERIFY(visibleIn(remove, named(ui.root, "signOutScroller")));
        QVERIFY(visibleIn(confirm, frame));
        // Also when the window shrinks, as a tiling desktop does, after the answer was chosen.
        const auto resizeBackAndForth = [&] {
            ui.window->resize(1280, 900);
            QTRY_COMPARE(named(ui.root, "signOutScroller")->property("contentY").toReal(), 0.0);
            ui.window->resize(720, 480);
            QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
            QTRY_VERIFY(visibleIn(remove, named(ui.root, "signOutScroller")));
        };
        resizeBackAndForth();
        if (QTest::currentTestFailed())
            return;
        pressKey(ui.window, Qt::Key_Tab);
        pressKey(ui.window, Qt::Key_Tab);
        QTRY_VERIFY(confirm->hasActiveFocus());
        resizeBackAndForth();
        if (QTest::currentTestFailed())
            return;
        pressKey(ui.window, Qt::Key_Return);

        QTRY_COMPARE(ui.backend->libraryRemovalPercent(), 40);
        QCOMPARE(sentToSignOutSidecar(script, "sign_out remove"), 1);
        auto *progress = named(ui.root, "libraryRemovalState");
        QVERIFY(progress && progress->isVisible());
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QVERIFY(!named(ui.root, "emptyState")->isVisible());
        QVERIFY(!named(ui.root, "sidebarSignInButton")->isVisible());
        QCOMPARE(uploads->property("pendingCount").toInt(), 0);
        ui.window->resize(1120, 740);
        QTRY_COMPARE(ui.root->width(), 1120.0);
        settle(ui.window);
        QVERIFY(ui.snapshot("removing"));
        // The progress stays in view whatever is picked meanwhile, Places included.
        pressChar(ui.window, 'P');
        QCOMPARE(ui.backend->activeView(), QString("map"));
        settle(ui.window);
        QVERIFY(progress->isVisible());
        ui.backend->setView("all");
        if (failing) {
            QVERIFY(finishSignOutRemoval(script, "fail"));
            QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
            QCOMPARE(ui.backend->errorMessage(),
                     QCoreApplication::translate("chitra::ICloudSource", "Couldn’t remove the whole library from this computer."
                                                 " Chitra will try again the next time it starts."));
            QVERIFY(ui.backend->noticeMessage().isEmpty()); // never "Library removed"
            QVERIFY(!progress->isVisible());
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
            return;
        }
        ui.notices.clear();
        QVERIFY(finishSignOutRemoval(script));
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        QTRY_VERIFY(named(ui.root, "emptySignInButton")->isVisible());
        QVERIFY(!progress->isVisible());
        QCOMPARE(ui.notices.size(), 1);
        if (language == "en")
            QCOMPARE(ui.notices.constLast(), QString("Library removed. 3.5 MB freed.")); // and its thumbnails
        QVERIFY(ui.backend->errorMessage().isEmpty());
        QVERIFY(ui.snapshot("removed"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void otherAccountKeepsOrClearsTheLibrary_data() { scrubberViewportAndReflow_data(); }

    // Signed in to another account: nothing happens to the old library until the user
    // chooses, by keyboard or mouse, and Cancel is what an absent-minded Return gets.
    void otherAccountKeepsOrClearsTheLibrary() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const auto sent = [](const QTemporaryDir &dir, const QByteArray &command) {
            QFile log(dir.filePath("other-account.commands"));
            return log.open(QIODevice::ReadOnly) ? log.readAll().split('\n').count(command) : 0;
        };
        for (const auto key : {Qt::Key_Return, Qt::Key_Escape}) {
            QTemporaryDir script;
            UiHarness ui;
            QVERIFY(ui.init("account-keep-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                            seedICloudLibrary, otherAccountSidecar(script.path()), true));
            auto *dialog = ui.window->findChild<QObject *>("accountDialog");
            QVERIFY(dialog);
            QTRY_VERIFY(dialog->property("opened").toBool());
            QTRY_VERIFY(ui.window->activeFocusItem());
            QCOMPARE(ui.window->activeFocusItem()->objectName(), QString("keepLibraryButton"));
            pressKey(ui.window, key);
            QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
            QTRY_VERIFY(!dialog->property("visible").toBool());
            QCOMPARE(ui.backend->totalCount(), 648);
            QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
            QCOMPARE(sent(script, "clear_library"), 0);
            QCOMPARE(sent(script, "sign_out"), 1);
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }

        QTemporaryDir script;
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("account-clear-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedICloudLibrary, otherAccountSidecar(script.path()), true));
        auto *dialog = ui.window->findChild<QObject *>("accountDialog");
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *keep = named(ui.root, "keepLibraryButton");
        auto *clear = named(ui.root, "clearLibraryButton");
        auto *text = named(ui.root, "accountDialogText");
        QVERIFY(keep && clear && text);
        QVERIFY(text->property("text").toString().contains("new@example.com"));
        // Everything is readable and inside the window, in every language and direction.
        for (auto *item : {keep, clear, text}) {
            QVERIFY(ui.root->boundingRect().contains(item->mapRectToItem(ui.root, item->boundingRect())));
            QVERIFY(item->width() >= item->implicitWidth() || item == text);
        }
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        QTest::qWait(250); // the dialog's fade, for the picture
        QVERIFY(ui.snapshot("dialog"));

        // App shortcuts and focus changes can't get past the question.
        pressChar(ui.window, 'R');
        QCOMPARE(ui.backend->totalCount(), 648);
        QCOMPARE(sent(script, "sync_start"), 0);

        pressKey(ui.window, Qt::Key_Backtab);
        QTRY_VERIFY(clear->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(sent(script, "clear_library"), 1);
        // It failed: the library is still there, and the question with it, on the safe button.
        QTRY_VERIFY(ui.backend->errorMessage().contains("disk full"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(keep->hasActiveFocus());
        QCOMPARE(ui.backend->totalCount(), 648);

        ui.backend->setView("favorites");
        QVERIFY(ui.backend->canGoBack());
        click(ui.window, clear);
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        // The new library only: no tile, view, history or "new" badge left from the old one.
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QTRY_VERIFY(ui.visibleTile("icloud|theirs"));
        QVERIFY(!ui.visibleTile("icloud|2026-12-0"));
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(!ui.backend->canGoBack());
        QVERIFY(!ui.backend->hasUnseenNewPhotos());
        QTRY_VERIFY(storedNewCutoff(ui.dir.filePath("data")) > 2000);
        QCOMPARE(sent(script, "sign_out"), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void heldDeletionsBannerReviewsAppliesAndIgnores_data() { scrubberViewportAndReflow_data(); }

    // The mass-delete guard (F2.14): the banner pushes the photos down, Review shows exactly
    // the held ones, and nothing goes before Apply. Ignore hides it until the set grows.
    void heldDeletionsBannerReviewsAppliesAndIgnores() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        // Held: all of March 2019, the fixture's only red photos, and one of the newest.
        const auto seed = [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT INTO pending_deletions (source_id, asset_id, held) SELECT source_id, asset_id, 1 "
                                        "FROM assets WHERE local_day = 20190315 OR asset_id = '2026-12-0';"
                                        // Another sync is still counting this one: not part of the held set.
                                        "INSERT INTO pending_deletions VALUES ('icloud', '2026-12-1', 0);");
        };
        QTemporaryDir scripts;
        const QString script = QDir(scripts.path()).filePath("deletions.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/deletions_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto applied = [&] {
            QList<int> counts;
            QFile log(QDir(scripts.path()).filePath("deletions.commands"));
            if (log.open(QIODevice::ReadOnly)) {
                for (const QByteArray &line : log.readAll().split('\n')) {
                    const QJsonObject message = QJsonDocument::fromJson(line).object();
                    if (message.value("cmd") == "deletions_apply")
                        counts << message.value("revision").toInt() - 100; // the fake numbers sets by size
                }
            }
            return counts;
        };
        const auto syncReports = [&](const QByteArray &events) {
            return writeFile(QDir(scripts.path()).filePath("deletions.events"), events);
        };

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QVERIFY(ui.init("deletions-" + QString::fromLatin1(QTest::currentDataTag()), language, light, seed, script, true));
        auto *banner = named(ui.root, "deletionsBanner");
        auto *text = named(ui.root, "deletionsText");
        auto *review = named(ui.root, "reviewDeletionsButton");
        auto *apply = named(ui.root, "applyDeletionsButton");
        auto *ignore = named(ui.root, "ignoreDeletionsButton");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(banner && text && review && apply && ignore && gridArea);
        QTRY_VERIFY(banner->isVisible());
        QCOMPARE(ui.backend->totalCount(), 648);

        // Above the photos, never over them, and whole at every width.
        for (const int width : {720, 1280}) {
            ui.window->resize(width, 800);
            QTRY_COMPARE(int(ui.root->width()), width);
            settle(ui.window);
            QTRY_VERIFY(gridArea->mapToScene(QPointF()).y() >= banner->mapToScene(QPointF(0, banner->height())).y());
            QVERIFY(text->property("text").toString().contains("7") || language == "ar");
            for (auto *item : {text, review, apply, ignore}) {
                QVERIFY(banner->boundingRect().contains(item->mapRectToItem(banner, item->boundingRect())));
                QVERIFY(item == text || item->width() >= item->implicitWidth());
            }
            QVERIFY(!text->mapRectToScene(text->boundingRect()).intersects(review->mapRectToScene(review->boundingRect())));
            QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
            QVERIFY(ui.snapshot(QStringLiteral("banner-%1").arg(width)));
        }

        // Review: the held photos, and only those, in the ordinary grid.
        click(ui.window, review);
        QTRY_COMPARE(ui.backend->activeView(), QString("deletions"));
        QTRY_COMPARE(ui.backend->totalCount(), 7);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        QVERIFY(!ui.visibleTile("icloud|2026-12-1"));
        ui.verifyTileRenderedColor("icloud|2019-03-5", [](QColor c) { return c.red() > 150 && c.green() < 100; }, "held photo");
        QVERIFY(banner->isVisible() && !review->isVisible());
        QVERIFY(ui.snapshot("review"));

        // Ignore by keyboard: Return presses the button, not a photo, and the photos stay.
        ignore->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!banner->isVisible());
        QVERIFY(!ui.backend->viewerOpen());
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QVERIFY(applied().isEmpty());
        // The hidden button gave the keyboard back to the photos.
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        pressKey(ui.window, Qt::Key_Home);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // Later syncs don't ask again, unless more deletions joined.
        QVERIFY(syncReports(R"([{"count": 6, "notify": false}, {"count": 7, "notify": false}])"));
        QSignalSpy synced(ui.backend.get(), &chitra::Backend::heldDeletionsChanged);
        ui.backend->refreshNow();
        QTRY_VERIFY(!QFile::exists(QDir(scripts.path()).filePath("deletions.events"))); // reported
        QTest::qWait(100);
        QCOMPARE(synced.count(), 0);
        QVERIFY(!banner->isVisible());
        QVERIFY(syncReports(R"([{"count": 7, "notify": true}])"));
        ui.backend->refreshNow();
        QTRY_VERIFY(banner->isVisible());

        // Apply: the count it showed, and exactly those photos go.
        click(ui.window, apply);
        QTRY_VERIFY(!banner->isVisible());
        QTRY_COMPARE(applied(), QList<int>{7});
        QTRY_COMPARE(ui.backend->totalCount(), 641);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-1"));
        QVERIFY(!ui.visibleTile("icloud|2026-12-0"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Review shows the held photos of both libraries while the user looks at one, and says so:
    // no library name in its header, and Shift+L is announced when the sidebar can't show it.
    void heldDeletionsReviewIsNotHeldToOneLibrary() {
        const auto seed = [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id = '2026-12-0';"
                                        "INSERT INTO pending_deletions (source_id, asset_id, held) SELECT source_id, asset_id, 1 "
                                        "FROM assets WHERE asset_id IN ('2026-12-0', '2026-12-1');");
        };
        QTemporaryDir scripts;
        const QString script = QDir(scripts.path()).filePath("deletions.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/deletions_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        UiHarness ui;
        QVERIFY(ui.init("deletions-libraries", "en", false, seed, script, true));
        auto *banner = named(ui.root, "deletionsBanner");
        auto *label = named(ui.root, "viewLibraryLabel");
        QVERIFY(banner && label);
        QTRY_VERIFY(banner->isVisible());
        QTRY_VERIFY(ui.backend->hasSharedLibrary());
        ui.backend->setLibrary("personal");
        QTRY_COMPARE(ui.backend->totalCount(), 647);
        QTRY_VERIFY(label->isVisible());

        click(ui.window, named(ui.root, "reviewDeletionsButton"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") && ui.visibleTile("icloud|2026-12-1"));
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QVERIFY(!label->isVisible());
        QVERIFY(ui.snapshot("review"));

        auto *combo = named(ui.root, "librarySwitcher"); // still says which library the counts are
        QVERIFY(combo && combo->isVisible());
        QCOMPARE(combo->property("displayText").toString(), QString("Personal Library"));
        pressKey(ui.window, Qt::Key_L, Qt::ShiftModifier);
        QCOMPARE(ui.backend->library(), QString("shared"));
        QVERIFY(ui.backend->noticeMessage().isEmpty());
        QTRY_COMPARE(ui.backend->allCount(), 1);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") && ui.visibleTile("icloud|2026-12-1"));
        pressKey(ui.window, Qt::Key_S);
        QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
        pressKey(ui.window, Qt::Key_L, Qt::ShiftModifier);
        QCOMPARE(ui.backend->library(), QString("both"));
        QCOMPARE(ui.backend->noticeMessage(), QString("Both Libraries"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void syncRecoveryKeyboardWithSidebarHidden_data() { scrubberViewportAndReflow_data(); }

    void syncRecoveryKeyboardWithSidebarHidden() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "session_expired", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-hidden-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("session_expired"));
        pressChar(ui.window, 'S');
        QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
        auto *fallback = named(ui.root, "bannerActionButton");
        QVERIFY(fallback && inViewport(fallback, ui.root));
        auto *signIn = ui.window->findChild<QObject *>("signInDialog");
        QVERIFY(signIn);
        click(ui.window, fallback);
        QTRY_VERIFY(signIn->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!signIn->property("visible").toBool());
        QTRY_VERIFY(fallback->hasActiveFocus());
        for (const auto key : {Qt::Key_Space, Qt::Key_Return}) {
            pressKey(ui.window, key);
            QTRY_VERIFY(signIn->property("opened").toBool());
            QVERIFY(!ui.backend->viewerOpen());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!signIn->property("visible").toBool());
        }
        auto *background = fallback->property("background").value<QObject *>();
        QVERIFY(background);
        QVERIFY2(QQmlProperty(background, "border.width").read().toInt() > 0, "keyboard recovery action has no visible focus ring");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #789: a short sync changes nothing in the header. One that lasts gets a dot, and nothing turns.
    void theCloudIsStillAndGetsADot() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-dot", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *header = named(ui.root, "syncHeader");
        auto *dot = named(ui.root, "syncDot");
        auto *sidebar = named(ui.root, "sidebar");
        QVERIFY(header && dot && sidebar);
        const auto phase = [&](const QString &name) {
            if (!syncStatusState(script.path(), "authenticated", name))
                return false;
            ui.backend->retryAuth();
            return QTest::qWaitFor([&] { return ui.backend->syncPhase() == name && ui.backend->authState() == "authenticated"; }, 5000);
        };
        const auto picture = [&] {
            settle(ui.window);
            const QImage frame = grabScene(ui.window);
            const qreal scale = qreal(frame.width()) / ui.window->width();
            const QRectF area = header->mapRectToScene(header->boundingRect());
            return frame.copy(QRectF(area.topLeft() * scale, area.size() * scale).toRect());
        };
        QCOMPARE(header->property("dotDelay").toInt(), 3000);
        const QImage idle = picture();
        QVERIFY(phase("changes"));
        QCOMPARE(header->property("coreState").toString(), QString("syncing"));
        QVERIFY(!dot->isVisible());
        QVERIFY(!named(ui.root, "syncRing"));
        QCOMPARE(picture(), idle);
        QVERIFY(phase("idle"));

        // What the user started has its dot at once.
        const auto upload = [&](const QString &state) {
            return syncStatusState(script.path(), "authenticated", "idle", false, 0,
                {{"events", QJsonArray{QJsonObject{{"event", "upload_state"}, {"upload_id", 1}, {"state", state}}}}});
        };
        QVERIFY(upload("uploading"));
        ui.backend->refreshNow();
        QTRY_VERIFY(ui.backend->uploads()->property("uploading").toBool());
        QVERIFY(dot->isVisible() && !header->property("longSync").toBool());
        // Nor does its time count for a sync that comes along.
        header->setProperty("dotDelay", 50);
        QTest::qWait(150);
        QVERIFY(!header->property("longSync").toBool());
        header->setProperty("dotDelay", 3000);
        QVERIFY(upload("discarded"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!ui.backend->uploads()->property("uploading").toBool());
        QTRY_VERIFY(!dot->isVisible());

        header->setProperty("dotDelay", 100);
        QVERIFY(phase("changes"));
        QTRY_VERIFY(dot->isVisible());
        QVERIFY(picture() != idle);
        QVERIFY(ui.snapshot("dot"));
        QVERIFY(phase("idle"));
        QVERIFY(!dot->isVisible());
        QVERIFY(!header->property("longSync").toBool());
        QCOMPARE(picture(), idle);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #789: an import with a known total shows how far it is, on the cloud and in its menu. The line
    // under the top bar is gone.
    void anImportShowsHowFarItIs_data() { scrubberViewportAndReflow_data(); }
    void anImportShowsHowFarItIs() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl", false, 125'480)); // of 300,000
        UiHarness ui;
        QVERIFY(ui.init("sync-ring-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->syncSynced(), 125'480);
        auto *header = named(ui.root, "syncHeader");
        header->setProperty("dotDelay", 0);
        QVERIFY(!named(ui.root, "syncProgressBar"));
        QTRY_VERIFY(named(ui.root, "syncRing"));
        QTRY_COMPARE(named(ui.root, "syncRing")->property("percent").toInt(), 41);
        QVERIFY(!named(ui.root, "syncDot")->isVisible());
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, named(ui.root, "syncStatusButton"));
        QTRY_VERIFY(popup->property("opened").toBool());
        settle(ui.window); // laid out
        auto *bar = named(ui.root, "syncMenuBar");
        auto *fill = named(ui.root, "syncMenuBarFill");
        QVERIFY(bar && bar->isVisible() && bar->width() > 100 && fill);
        QCOMPARE(bar->property("fraction").toDouble(), 125'480 / 300'000.0);
        QCOMPARE(fill->width(), bar->width() * 125'480 / 300'000.0);
        // It fills from the leading side.
        QCOMPARE(fill->mapToItem(bar, QPointF()).x() > 1, language == "ar");
        QVERIFY(!named(ui.root, "syncRefreshAction")->isVisible()); // a sync runs
        QVERIFY(ui.snapshot("menu"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popup->property("visible").toBool());

        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->syncPhase(), QString("idle"));
        QVERIFY(!named(ui.root, "syncRing"));
        QVERIFY(!bar->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #789: a sidebar row under the pointer is washed, less than the open one.
    void sidebarRowsAnswerThePointer() {
        UiHarness ui;
        QVERIFY(ui.init("sidebar-hover", "en", false, seedMultiYearCatalog));
        auto *open = named(ui.root, "navAll");
        auto *row = named(ui.root, "navFavorites");
        QVERIFY(open && row);
        const auto colorIn = [&](QQuickItem *item) {
            settle(ui.window);
            const QImage frame = grabScene(ui.window);
            const QPointF at = item->mapToScene(QPointF(item->width() * 0.7, item->height() / 2));
            return frame.pixelColor((at * (qreal(frame.width()) / ui.window->width())).toPoint());
        };
        const auto away = [](const QColor &a, const QColor &b) {
            return std::abs(a.red() - b.red()) + std::abs(a.green() - b.green()) + std::abs(a.blue() - b.blue());
        };
        QTest::mouseMove(ui.window, QPoint(ui.window->width() / 2, ui.window->height() / 2));
        const QColor plain = colorIn(row), selected = colorIn(open);
        QTest::mouseMove(ui.window, row->mapToScene(QPointF(row->width() / 2, row->height() / 2)).toPoint());
        QTRY_VERIFY(colorIn(row) != plain);
        QVERIFY(away(colorIn(row), plain) < away(selected, plain));
        QTest::mouseMove(ui.window, QPoint(ui.window->width() / 2, ui.window->height() / 2));
        QTRY_COMPARE(colorIn(row), plain);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #789: one highlight under the chosen of Years, Months, Days and All Photos, which slides there
    // unless the desktop's animations are off.
    void theChosenSegmentsHighlight_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("animations");
        QTest::newRow("en") << "en" << true;
        QTest::newRow("ar") << "ar" << true;
        QTest::newRow("still") << "en" << false;
    }
    void theChosenSegmentsHighlight() {
        QFETCH(QString, language);
        QFETCH(bool, animations);
        UiHarness ui;
        ui.desktopAnimations = animations;
        QVERIFY(ui.init("granularity-" + QString::fromLatin1(QTest::currentDataTag()), language, false, seedMultiYearCatalog));
        settle(ui.window);
        auto *highlight = named(ui.root, "granularityHighlight");
        QVERIFY(highlight);
        const auto under = [&](const QString &id) {
            auto *segment = named(ui.root, "granularity_" + id);
            if (!segment)
                return false;
            const QRectF want = segment->mapRectToItem(highlight->parentItem(), segment->boundingRect());
            return std::abs(highlight->x() - want.x()) < 0.5 && std::abs(highlight->width() - want.width()) < 0.5;
        };
        QVERIFY(under(ui.backend->gridGranularity())); // in place from the start
        for (const QString &id : {QString("all"), QString("days")}) {
            // Whether it was ever drawn on the way there, short of the segment.
            bool slid = false;
            const auto watch = connect(highlight, &QQuickItem::xChanged, this, [&] {
                slid |= highlight->parentItem()->property("travelled").toDouble() < 1;
            });
            click(ui.window, named(ui.root, "granularity_" + id));
            if (!animations)
                QVERIFY(under(id));
            QTRY_VERIFY(under(id));
            QTest::qWait(250); // past the slide
            QVERIFY(under(id));
            disconnect(watch);
            QCOMPARE(slid, animations);
        }
        // A new language lays the segments out again: in place, not sliding.
        QVERIFY(writeFile(ui.dir.filePath("language"), "de"));
        QTRY_COMPARE(ui.translator->language(), QString("de"));
        settle(ui.window);
        QCOMPARE(highlight->parentItem()->property("travelled").toDouble(), 1.0);
        QVERIFY(under("days"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #789: the menus grow into place, but work from their first frame, and are gone at once when closed.
    // Checked without waiting: 180 ms with an empty menu, or with keys that reach the photos, is the bug.
    void menusWorkBeforeTheyFinishGrowing_data() {
        QTest::addColumn<QString>("buttonName");
        QTest::addColumn<QString>("menuName");
        QTest::addColumn<bool>("animations");
        for (const bool animations : {true, false}) {
            const char *how = animations ? "animated" : "still";
            QTest::addRow("chitra-%s", how) << "applicationMenuButton" << "applicationMenu" << animations;
            QTest::addRow("icloud-%s", how) << "syncStatusButton" << "syncDetailsPopup" << animations;
        }
    }
    void menusWorkBeforeTheyFinishGrowing() {
        QFETCH(QString, buttonName);
        QFETCH(QString, menuName);
        QFETCH(bool, animations);
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        UiHarness ui;
        ui.desktopAnimations = animations;
        QVERIFY(ui.init("menu-grow", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        settle(ui.window);
        auto *menu = ui.window->findChild<QObject *>(menuName);
        auto *button = named(ui.root, buttonName);
        QVERIFY(menu && button);
        const double full = menu->property("height").toDouble();
        button->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(menu->property("opened").toBool());
        QVERIFY(!button->hasActiveFocus());
        QTRY_COMPARE(menu->property("opacity").toDouble(), 1.0);
        QTRY_COMPARE(menu->property("scale").toDouble(), 1.0);
        QVERIFY(menu->property("height").toDouble() >= full);
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(!menu->property("visible").toBool());
        QTRY_VERIFY(button->hasActiveFocus());
        // Whether it was ever drawn on the way there.
        bool grew = false;
        const auto look = [&] { grew |= menu->property("opacity").toDouble() < 1; };
        connect(ui.window, &QQuickWindow::afterAnimating, this, look);
        click(ui.window, button);
        QVERIFY(menu->property("opened").toBool());
        QTRY_COMPARE(menu->property("opacity").toDouble(), 1.0);
        QTest::qWait(250);
        QCOMPARE(grew, animations);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q71: where the desktop's windows are square, so is what floats over the photos.
    void toastsFollowTheDesktopsCorners() {
        UiHarness ui;
        QVERIFY(ui.init("toast-corners", "en", false, seedMultiYearCatalog));
        settle(ui.window);
        for (const QString &name : {QString("noticeToast"), QString("uploadUndoToast")}) {
            auto *toast = ui.window->findChild<QQuickItem *>(name);
            QVERIFY2(toast, qPrintable(name));
            QCOMPARE(toast->property("radius").toDouble(), 0.0);
        }
    }

    void syncStatusAccessibleNameDoesNotAnnounceProgress() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl"));
        UiHarness ui;
        QVERIFY(ui.init("sync-progress-name", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->syncSynced(), 125480);
        auto *button = named(ui.root, "syncStatusButton");
        QVERIFY(button);
        auto *accessible = QAccessible::queryAccessibleInterface(button);
        QVERIFY(accessible);
        const QString name = accessible->text(QAccessible::Name);
        QVERIFY(!name.isEmpty());
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl", false, 125481));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->syncSynced(), 125481);
        QCOMPARE(accessible->text(QAccessible::Name), name);
    }

    void syncControlsReturnFocusToPhotos() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl"));
        UiHarness ui;
        QVERIFY(ui.init("sync-grid-focus", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->syncPhase(), QString("crawl"));
        auto *action = named(ui.root, "syncPauseButton");
        click(ui.window, action);
        QVERIFY(ui.backend->syncPaused());
        // A clicked control must not keep a focus ring, or the keyboard.
        QVERIFY(!action->hasActiveFocus());
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        click(ui.window, status); // The icon closes what it opened.
        QTRY_VERIFY(!popup->property("visible").toBool());
        QVERIFY(!status->hasActiveFocus());
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        click(ui.window, ui.visibleTile("icloud|2026-12-0"));
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY2(ui.backend->syncPaused(), "Return toggled the previously clicked sync control instead of opening the selected photo");
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("2026-12-0"));
    }

    // Pausing must stay possible without a mouse now that an idle header shows no pause button.
    void syncDetailsKeyboardPausesAndReturnsFocus() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-details-keyboard", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(status && popup);
        for (int i = 0; i < 2; ++i) {
            status->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(popup->property("opened").toBool());
            auto *updates = popup->findChild<QQuickItem *>("syncUpdatesAction");
            auto *refresh = popup->findChild<QQuickItem *>("syncRefreshAction");
            QVERIFY(updates && refresh);
            if (!ui.backend->syncPaused()) {
                QTRY_VERIFY(refresh->hasActiveFocus());
                pressKey(ui.window, Qt::Key_Down);
            }
            QTRY_VERIFY(updates->hasActiveFocus());
            auto *accessible = QAccessible::queryAccessibleInterface(updates);
            QVERIFY(accessible);
            QCOMPARE(accessible->role(), QAccessible::Button);
            const bool paused = ui.backend->syncPaused();
            pressKey(ui.window, Qt::Key_Space);
            QCOMPARE(ui.backend->syncPaused(), !paused);
            QVERIFY(!ui.backend->viewerOpen());
            QTRY_VERIFY(!popup->property("visible").toBool());
            QTRY_VERIFY(status->hasActiveFocus());
        }
        for (const auto closeKey : {Qt::Key_Tab, Qt::Key_Backtab, Qt::Key_Escape}) {
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(popup->property("opened").toBool());
            if (closeKey == Qt::Key_Tab) {
                pressKey(ui.window, Qt::Key_End);
                QTRY_VERIFY(popup->findChild<QQuickItem *>("signOutAction")->hasActiveFocus());
            }
            pressKey(ui.window, closeKey);
            QTRY_VERIFY(!popup->property("visible").toBool());
            QTRY_VERIFY(status->hasActiveFocus());
        }
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
        QVERIFY(ui.backend->syncPaused());
        QTRY_VERIFY(!popup->property("visible").toBool());
        QTRY_VERIFY(status->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        ui.notices.clear();
        pressKey(ui.window, Qt::Key_R);
        QVERIFY(ui.backend->syncPaused());
        QTRY_VERIFY(!popup->property("visible").toBool());
        QCOMPARE(ui.notices.size(), 1); // Shift+R resumes
        QTRY_VERIFY(status->hasActiveFocus());
    }

    void syncMenuActionsDismissAndRecover_data() { scrubberViewportAndReflow_data(); }

    void syncMenuActionsDismissAndRecover() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-menu-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(status && popup);
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(ui.snapshot("initial"));
        auto *refresh = named(ui.root, "syncRefreshAction");
        auto *updates = named(ui.root, "syncUpdatesAction");
        auto *recovery = named(ui.root, "syncAttentionAction");
        auto *detail = named(ui.root, "syncDetailLabel");
        QVERIFY(refresh && updates && recovery && detail);
        QVERIFY(refresh->isVisible() && updates->isVisible());
        QVERIFY(!recovery->isVisible() && !detail->isVisible());
        const auto starts = [&] {
            QFile log(script.filePath("commands.jsonl"));
            if (!log.open(QIODevice::ReadOnly))
                return -1;
            int count = 0;
            for (const auto &line : log.readAll().split('\n'))
                count += QJsonDocument::fromJson(line).object().value("cmd").toString() == "sync_start";
            return count;
        };
        // The app starts a sync itself once it is signed in, which the sidecar may log only now.
        constexpr int before = 1;
        QTRY_COMPARE(starts(), before);
        QVERIFY(ui.snapshot("connected"));
        click(ui.window, refresh);
        QTRY_COMPARE(starts(), before + 1);
        QTRY_VERIFY(!popup->property("visible").toBool());
        QVERIFY(!status->hasActiveFocus());

        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        click(ui.window, updates);
        QVERIFY(ui.backend->syncPaused());
        QTRY_VERIFY(!popup->property("visible").toBool());
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(!refresh->isVisible() && detail->isVisible());
        QCOMPARE(detail->property("text").toString(), QCoreApplication::translate("SyncStatus", "Photos you open still download"));
        QVERIFY(ui.snapshot("paused"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        click(ui.window, ui.visibleTile("icloud|2026-12-0"));
        QTRY_VERIFY(!popup->property("visible").toBool());
        click(ui.window, ui.visibleTile("icloud|2026-12-0"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("2026-12-0"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        for (const QString &auth : {QString("offline"), QString("needs_login"), QString("session_expired"),
                                   QString("needs_2fa"), QString("adp_blocked"), QString("account_mismatch")}) {
            QVERIFY(syncStatusState(script.path(), auth, "idle"));
            ui.backend->retryAuth();
            QTRY_COMPARE(ui.backend->authState(), auth);
            if (auth == "account_mismatch") {
                // The account safety dialog takes priority over the status menu.
                auto *account = ui.window->findChild<QObject *>("accountDialog");
                QVERIFY(account);
                QTRY_VERIFY(account->property("opened").toBool());
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY(!account->property("visible").toBool());
                QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
                QVERIFY(ui.backend->syncPaused());
                QCOMPARE(ui.backend->totalCount(), 648);
                continue;
            }
            auto *twoFactor = ui.window->findChild<QObject *>("twoFactorDialog");
            if (auth == "needs_2fa") {
                QTRY_VERIFY(twoFactor->property("opened").toBool());
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY(!twoFactor->property("visible").toBool());
            }
            status->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(popup->property("opened").toBool());
            QTRY_VERIFY(recovery->hasActiveFocus());
            QVERIFY(!refresh->isVisible() && !updates->isVisible());
            auto *background = recovery->property("background").value<QObject *>();
            QVERIFY(background);
            QCOMPARE(background->property("color").value<QColor>(), ui.theme->accent());
            auto *label = named(ui.root, "syncAttentionActionLabel");
            QVERIFY(label && label->property("contentWidth").toReal() <= label->width() + 1);
            QVERIFY(ui.snapshot(auth));
            if (auth == "offline" || auth == "adp_blocked") {
                QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
                pressKey(ui.window, Qt::Key_Return);
                QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
            } else {
                pressKey(ui.window, Qt::Key_Return);
                auto *dialog = ui.window->findChild<QObject *>(auth == "needs_2fa" ? "twoFactorDialog" : "signInDialog");
                QVERIFY(dialog);
                QTRY_VERIFY(dialog->property("opened").toBool());
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY2(!dialog->property("visible").toBool(), qPrintable(auth));
            }
            QTRY_VERIFY(!popup->property("visible").toBool());
            QVERIFY(ui.backend->syncPaused());
            QCOMPARE(ui.backend->totalCount(), 648);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The header offers an action only when it helps: quick checks run on every focus and must not flash one.
    void syncHeaderOffersActionOnlyWhenUseful() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-header-action", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *action = named(ui.root, "syncPauseButton");
        auto *status = named(ui.root, "syncStatusButton");
        QVERIFY(action && status);
        settle(ui.window);
        const QPointF position = status->mapToScene(QPointF());
        for (const QString &phase : {QString("changes"), QString("albums"), QString("crawl"), QString("idle")}) {
            QVERIFY(syncStatusState(script.path(), "authenticated", phase));
            ui.backend->retryAuth();
            QTRY_COMPARE(ui.backend->syncPhase(), phase);
            QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
            settle(ui.window);
            QVERIFY2(action->isVisible() == (phase == "crawl"), qPrintable(phase));
            QCOMPARE(status->mapToScene(QPointF()), position);
        }
        QVERIFY(syncStatusState(script.path(), "offline", "idle"));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->authState(), QString("offline"));
        QTRY_VERIFY(action->isVisible());
        QCOMPARE(action->property("text").toString(), QString("Retry"));
        QCOMPARE(status->mapToScene(QPointF()), position);
    }

    void syncAttentionTabDoesNotTrapFocus() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "session_expired", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-tab-attention", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("session_expired"));
        // A test-only third focus target detects a cycle confined to the two sync controls.
        QQuickItem sentinel(ui.root);
        sentinel.setWidth(32);
        sentinel.setHeight(32);
        sentinel.setActiveFocusOnTab(true);
        click(ui.window, named(ui.root, "syncStatusButton"));
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QTRY_VERIFY(popup->property("opened").toBool());
        click(ui.window, named(ui.root, "syncAttentionAction"));
        auto *signIn = ui.window->findChild<QObject *>("signInDialog");
        QTRY_VERIFY(signIn->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!signIn->property("visible").toBool());
        bool escaped = false;
        // Walk the actual focus chain: new timeline controls legitimately add Tab stops.
        QSet<QQuickItem *> visited;
        while (!escaped) {
            pressKey(ui.window, Qt::Key_Tab);
            escaped = sentinel.hasActiveFocus();
            auto *focused = ui.window->activeFocusItem();
            if (visited.contains(focused))
                break;
            visited.insert(focused);
        }
        QVERIFY2(escaped, "Tab is trapped between the attention action and status icon");
    }

    void syncHeaderNeverOverlapsBrand_data() { scrubberViewportAndReflow_data(); }

    // Reproduces the original paint overflow: long sync text shrank the brand below its glyph width.
    void syncHeaderNeverOverlapsBrand() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl"));
        const QString executable = syncStatusSidecar(script.path());
        QVERIFY(!executable.isEmpty());
        UiHarness ui;
        QVERIFY(ui.init("sync-header-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog, executable, true));
        QTRY_COMPARE(ui.backend->syncPhase(), QString("crawl"));
        auto *sidebar = named(ui.root, "sidebar");
        auto *brand = findItem(sidebar, [](QQuickItem *item) { return item->property("text").toString() == "Chitra"; });
        QVERIFY(brand);
        const QList<QSize> sizes = isOffscreenPlatform() ? QList<QSize>{QSize(720, 540), QSize(1120, 740)}
                                                        : QList<QSize>{ui.window->size()};
        for (const auto size : sizes) {
            if (isOffscreenPlatform())
                ui.window->resize(size);
            QTRY_COMPARE(ui.root->width(), qreal(size.width()));
            settle(ui.window);
            QVERIFY2(brand->width() >= brand->property("contentWidth").toReal(), "sync controls squeeze the app name below its painted text width");
            const QRectF brandRect = brand->mapRectToItem(sidebar, brand->boundingRect());
            for (const QString &name : {QString("syncStatusButton"), QString("syncPauseButton")}) {
                auto *control = named(ui.root, name);
                QVERIFY(control && inViewport(control, sidebar));
                QVERIFY(!brandRect.intersects(control->mapRectToItem(sidebar, control->boundingRect())));
                QVERIFY(control->height() >= 32);
            }
            const QRectF statusRect = named(ui.root, "syncStatusButton")->mapRectToItem(sidebar, named(ui.root, "syncStatusButton")->boundingRect());
            QCOMPARE(qRound(language == "ar" ? statusRect.left() : sidebar->width() - statusRect.right()), 12);
        }
        auto *status = named(ui.root, "syncStatusButton");
        const QPointF position = status->mapToScene(QPointF());
        click(ui.window, named(ui.root, "syncPauseButton"));
        QTRY_VERIFY(ui.backend->syncPaused());
        QTRY_VERIFY(!ui.backend->syncBusy());
        settle(ui.window);
        QCOMPARE(status->mapToScene(QPointF()), position);
        auto *resume = named(ui.root, "syncPauseButton");
        QVERIFY(resume->isVisible() && !resume->property("text").toString().isEmpty());
        QVERIFY(!brand->mapRectToItem(sidebar, brand->boundingRect()).intersects(resume->mapRectToItem(sidebar, resume->boundingRect())));
        QVERIFY(brand->width() >= brand->property("contentWidth").toReal());
        QVERIFY(ui.snapshot("paused"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #639: after the sidecar stopped by itself the session is as it was, so only Retry is offered.
    // Turned away because Chitra is already open, the window says so.
    void aStoppedSidecarOffersNoSignIn_data() {
        QTest::addColumn<bool>("alreadyOpen");
        QTest::newRow("crashed") << false;
        QTest::newRow("already-open") << true;
    }
    void aStoppedSidecarOffersNoSignIn() {
        QFETCH(bool, alreadyOpen);
        QJsonObject more{{"dies", true}};
        if (alreadyOpen)
            more.insert("events", QJsonArray{QJsonObject{{"event", "error"}, {"code", "app_connected"},
                                                         {"message", "Chitra is already connected to this library"}}});
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle", false, 0, more));
        const QString executable = syncStatusSidecar(script.path());
        QVERIFY(!executable.isEmpty());
        UiHarness ui;
        QVERIFY(ui.init(alreadyOpen ? "already-open" : "sidecar-stopped", "en", false, {}, executable, true));
        QTRY_COMPARE(ui.backend->authState(), QString(alreadyOpen ? "already_open" : "offline"));
        settle(ui.window);
        auto *quick = named(ui.root, "syncPauseButton");
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(quick && status && status->isVisible() && popup);
        for (const char *name : {"sidebarSignInButton", "emptySignInButton", "bannerActionButton"}) {
            auto *button = named(ui.root, name);
            QVERIFY2(button && !button->isVisible(), name);
        }
        if (alreadyOpen) { // with the sidebar closed, the banner says so and offers Retry too (#729)
            pressChar(ui.window, 'S');
            QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
            auto *banner = named(ui.root, "bannerActionButton");
            QTRY_VERIFY(banner->isVisible());
            QVERIFY(inViewport(banner, ui.root));
            QCOMPARE(banner->property("text").toString(), QString("Retry"));
            pressChar(ui.window, 'S');
            QTRY_VERIFY(named(ui.root, "sidebar")->isVisible());
            settle(ui.window);
        }
        QCOMPARE(quick->isVisible(), !alreadyOpen);
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        auto *retry = named(ui.root, "syncAttentionAction");
        QVERIFY(retry && retry->isVisible());
        QCOMPARE(retry->property("text").toString(), QString("Retry"));
        if (alreadyOpen) {
            QCOMPARE(ui.backend->errorMessage(), QString("Chitra is already open with this library."));
            auto *header = named(ui.root, "syncHeader");
            QCOMPARE(header->property("statusText").toString(), QString("iCloud sync unavailable"));
            QCOMPARE(header->property("detailText").toString(), ui.backend->errorMessage());
        }
        QVERIFY(ui.snapshot("details"));
        // Retry connects again, and the session needs no sign-in.
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        click(ui.window, retry);
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A library this Chitra can't open (here one from a newer version; an older window that has it
    // open is the same, #729) leaves the window without what the open sets up: uploads, Info, the
    // map, album changes. The window still works: no empty Undo, no errors from what isn't there.
    void aLibraryThatDidNotOpenLeavesAWorkingWindow() {
        const auto seedTooNew = [](const QString &dataDir, const QString &) {
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw, "PRAGMA user_version = 1000000;", nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        };
        UiHarness ui;
        QVERIFY(ui.init("library-not-open", "en", false, seedTooNew));
        QVERIFY2(ui.backend->errorMessage().contains("newer version of Chitra"), qPrintable(ui.backend->errorMessage()));
        QVERIFY(!ui.backend->uploads() && !ui.backend->info() && !ui.backend->mapControllerObject());
        settle(ui.window);
        auto *toast = named(ui.root, "uploadUndoToast");
        QVERIFY(toast && !toast->isVisible());
        // What the keys reach without the library: Info, Undo, Paste, the sync details and their upload lines.
        pressChar(ui.window, 'I');
        pressKey(ui.window, Qt::Key_Z, Qt::ControlModifier);
        pressKey(ui.window, Qt::Key_V, Qt::ControlModifier);
        click(ui.window, named(ui.root, "syncStatusButton"));
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QTRY_VERIFY(popup && popup->property("opened").toBool());
        settle(ui.window);
        QVERIFY(!toast->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #661: where the library's folder can't hold a server (no locks or sockets), nothing syncs, the
    // menu says why in one line, and its action opens Diagnostics, where the details are.
    void aLibraryThatCantSyncSaysWhy() {
        QTemporaryDir script;
        const QString sidecar = QDir(script.path()).filePath("chitra-sync");
        QVERIFY(writeFile(sidecar, "#!/bin/sh\nexit 4\n")); // what `start` says there
        QVERIFY(QFile::setPermissions(sidecar, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        UiHarness ui;
        QVERIFY(ui.init("not-lockable", "en", false, seedMultiYearCatalog, sidecar, true));
        QTRY_COMPARE(ui.backend->authState(), QString("library_not_lockable"));
        QCOMPARE(ui.backend->errorMessage(), QString()); // no "stopped unexpectedly" over the photos
        auto *header = named(ui.root, "syncHeader");
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(header && status && popup);
        QCOMPARE(header->property("coreState").toString(), QString("attention"));
        QCOMPARE(header->property("statusText").toString(), QString("iCloud sync unavailable"));
        QCOMPARE(header->property("detailText").toString(),
                 QString("Chitra can’t sync a library on this drive. Keep it on a local disk."));
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        auto *attentionAction = named(ui.root, "syncAttentionAction");
        QVERIFY(attentionAction);
        QCOMPARE(attentionAction->property("text").toString(), QString("Diagnostics"));
        click(ui.window, attentionAction);
        auto *diagnostics = ui.window->findChild<QObject *>("debugDialog");
        QVERIFY(diagnostics);
        QTRY_VERIFY(diagnostics->property("opened").toBool());
    }

    void syncStatusActionsAndDetails_data() { scrubberViewportAndReflow_data(); }

    void syncStatusActionsAndDetails() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "session_expired", "idle"));
        const QString executable = syncStatusSidecar(script.path());
        QVERIFY(!executable.isEmpty());
        UiHarness ui;
        QVERIFY(ui.init("sync-actions-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog, executable, true));
        QTRY_COMPARE(ui.backend->authState(), QString("session_expired"));
        auto *header = named(ui.root, "syncHeader");
        QVERIFY(header);
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(status && popup);
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        auto *attentionAction = named(ui.root, "syncAttentionAction");
        QVERIFY(attentionAction);
        QMap<QString, QByteArray> iconMasks;
        const auto rememberIcon = [&] {
            auto *glyph = named(ui.root, "syncStateIcon");
            QVERIFY(glyph);
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(rendered.wait(2000));
            const QImage frame = grabScene(ui.window);
            const QRect bounds = (glyph->mapRectToScene(glyph->boundingRect()).toAlignedRect());
            // Derive the backing-buffer scale: grabWindow's DPR metadata can be rounded
            // differently from its actual dimensions under fractional software rendering.
            const qreal scaleX = qreal(frame.width()) / ui.window->width();
            const qreal scaleY = qreal(frame.height()) / ui.window->height();
            const QImage image = frame.copy(QRect(qRound(bounds.x() * scaleX), qRound(bounds.y() * scaleY),
                                                  qRound(bounds.width() * scaleX), qRound(bounds.height() * scaleY)));
            QVERIFY(!image.isNull());
            const QColor background = image.pixelColor(0, 0);
            QByteArray mask;
            int ink = 0;
            for (int y = 0; y < image.height(); ++y) {
                for (int x = 0; x < image.width(); ++x) {
                    const QColor pixel = image.pixelColor(x, y);
                    const bool painted = std::abs(pixel.red() - background.red()) + std::abs(pixel.green() - background.green())
                                       + std::abs(pixel.blue() - background.blue()) > 40;
                    mask.append(painted ? '1' : '0');
                    ink += painted;
                }
            }
            QVERIFY2(ink > 10, "status glyph did not render");
            iconMasks.insert(header->property("coreState").toString(), mask);
            const QString artifacts = qEnvironmentVariable("CHITRA_QA_ARTIFACTS");
            if (!artifacts.isEmpty())
                QVERIFY(image.save(QDir(artifacts).filePath(ui.artifactPrefix + "-icon-" + header->property("coreState").toString() + ".png")));
        };
        QCOMPARE(header->property("coreState").toString(), QString("attention"));
        QVERIFY(inViewport(attentionAction, named(ui.root, "sidebar")));
        rememberIcon();
        QVERIFY(ui.snapshot("attention"));
        click(ui.window, attentionAction);
        auto *signIn = ui.window->findChild<QObject *>("signInDialog");
        QVERIFY(signIn);
        QTRY_VERIFY(signIn->property("opened").toBool());
        QTRY_VERIFY(!popup->property("visible").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!signIn->property("visible").toBool());

        // The shortcut changes the saved preference, never the recovery action or auth state.
        pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
        QVERIFY(ui.backend->syncPaused());
        QCOMPARE(ui.backend->authState(), QString("session_expired"));
        QCOMPARE(header->property("coreState").toString(), QString("attention"));
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QVERIFY(ui.backend->syncPaused());
        QTRY_COMPARE(header->property("coreState").toString(), QString("paused"));
        rememberIcon();
        auto *action = named(ui.root, "syncPauseButton");
        QVERIFY(action && inViewport(action, named(ui.root, "sidebar")));
        auto *accessible = QAccessible::queryAccessibleInterface(action);
        QVERIFY(accessible);
        QCOMPARE(accessible->role(), QAccessible::Button);
        QVERIFY(!accessible->text(QAccessible::Name).isEmpty());
        QCOMPARE(action->property("activeFocusOnTab").toBool(), true);
        const auto statusPosition = status->mapToScene(QPointF());

        // Details are optional, close on Escape, and drop over the sidebar, never over photos.
        status->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(ui.backend->syncPaused());
        auto *sidebar = named(ui.root, "sidebar");
        auto *details = popup->property("contentItem").value<QQuickItem *>();
        QVERIFY(details);
        QVERIFY(sidebar->mapRectToScene(sidebar->boundingRect()).contains(details->mapRectToScene(details->boundingRect())));
        auto *updatesLabel = named(details, "syncUpdatesActionLabel");
        auto *updatesShortcut = named(details, "syncUpdatesActionShortcut");
        QVERIFY(updatesLabel && updatesShortcut);
        QVERIFY2(updatesLabel->property("contentWidth").toReal() <= updatesLabel->width() + 1, "the action label is cut off");
        QVERIFY(!updatesLabel->mapRectToScene(updatesLabel->boundingRect()).intersects(updatesShortcut->mapRectToScene(updatesShortcut->boundingRect())));
        QCOMPARE(updatesShortcut->mapToScene(QPointF()).x() < updatesLabel->mapToScene(QPointF()).x(), language == "ar");
        QVERIFY(ui.snapshot("details"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popup->property("opened").toBool());
        QTRY_VERIFY(status->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Backtab);
        QVERIFY(action->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(!ui.backend->syncPaused());
        QTRY_COMPARE(header->property("coreState").toString(), QString("connected"));
        QVERIFY(!ui.backend->viewerOpen()); // Space belongs to the focused button, not the grid shortcut.
        QVERIFY(!action->isVisible());
        QVERIFY2(status->hasActiveFocus(), "the keyboard stayed on the Resume button after it went away");
        rememberIcon();
        QCOMPARE(status->mapToScene(QPointF()), statusPosition);

        // Changing only the external protocol state exercises icon precedence and recovery.
        for (const auto &auth : {QString("offline"), QString("needs_login"), QString("adp_blocked")}) {
            QVERIFY(syncStatusState(script.path(), auth, "idle"));
            ui.backend->retryAuth();
            QTRY_COMPARE(ui.backend->authState(), auth);
            QTRY_COMPARE(header->property("coreState").toString(), auth == "offline" ? QString("unreachable") : QString("attention"));
            if (auth == "offline") {
                rememberIcon();
                QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
                click(ui.window, action); // Retry is available with details closed.
                QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
                QVERIFY(syncStatusState(script.path(), "offline", "idle"));
                ui.backend->retryAuth();
                QTRY_COMPARE(ui.backend->authState(), QString("offline"));
            }
            pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
            QVERIFY(ui.backend->syncPaused());
            QCOMPARE(ui.backend->authState(), auth);
            pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
            QVERIFY(!ui.backend->syncPaused());
        }
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl", true));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->syncPhase(), QString("crawl"));
        QTRY_COMPARE(header->property("coreState").toString(), QString("syncing"));
        rememberIcon();
        QCOMPARE(iconMasks.size(), 5);
        QSet<QByteArray> distinctMasks;
        for (const auto &mask : iconMasks)
            distinctMasks.insert(mask);
        QCOMPARE(distinctMasks.size(), 5); // Shapes differ independently of the theme colors.
        QTRY_VERIFY(action->isVisible());
        QVERIFY(ui.snapshot("importing"));
        click(ui.window, action);
        QVERIFY(ui.backend->syncPaused());
        QVERIFY(action->isEnabled());
        click(ui.window, action); // PR #103 permits a quick resume while stopping.
        QVERIFY(!ui.backend->syncPaused());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // With the recording on, what is typed into the password and code fields is never kept:
    // only that a key was pressed there, and when.
    void recordingKeepsNoSecrets() {
        const TestRecording recording;
        const QString &dir = recording.dir;
        UiHarness ui;
        const QString script = ui.dir.filePath("sidecar.py");
        QVERIFY(writeFile(script, "#!/usr/bin/env python3\n"
                                  "import json, sys\n"
                                  "def emit(obj):\n"
                                  "    print(json.dumps(obj), flush=True)\n"
                                  "answers = {'auth_resume': 'needs_login', 'auth_login': 'needs_2fa', 'auth_2fa': 'authenticated'}\n"
                                  "for line in sys.stdin:\n"
                                  "    msg = json.loads(line)\n"
                                  "    if msg.get('cmd') == 'hello':\n"
                                  "        emit({'event': 'hello', 'id': msg['id'], 'protocol': 8, 'ok': True})\n"
                                  "    elif msg.get('cmd') in answers:\n"
                                  "        emit({'event': 'auth_state', 'state': answers[msg['cmd']]})\n"));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("recording-secrets", "en", false, seedMultiYearCatalog, script, true));
        QVERIFY(ui.backend->recording());
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));

        // Characters typed nowhere else in this test.
        const QString password = QStringLiteral("QZ#JV"), code = QStringLiteral("860297");
        auto *signIn = ui.window->findChild<QObject *>("signInDialog");
        QVERIFY(signIn && QMetaObject::invokeMethod(signIn, "open"));
        QTRY_VERIFY(signIn->property("opened").toBool());
        auto *appleId = named(ui.root, "appleIdField");
        auto *passwordField = named(ui.root, "passwordField");
        QVERIFY(appleId && passwordField);
        QTRY_VERIFY(appleId->hasActiveFocus());
        settle(ui.window);
        typeText(ui.window, "tester@example.com"); // not a secret: recorded as typed
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(passwordField->hasActiveFocus());
        typeText(ui.window, password);
        pressKey(ui.window, Qt::Key_Return);
        auto *twoFactor = ui.window->findChild<QObject *>("twoFactorDialog");
        QTRY_VERIFY(twoFactor && twoFactor->property("opened").toBool());
        auto *codeField = named(ui.root, "twoFactorCodeField");
        QVERIFY(codeField);
        QTRY_VERIFY(codeField->hasActiveFocus());
        settle(ui.window);
        typeText(ui.window, code);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        // The ring as the session left it: a ring written out in full is deleted at the end.
        QFile ring(QDir(chitra::rec::ringDirectory(dir)).filePath("ring"));
        QVERIFY(ring.open(QIODevice::ReadOnly));
        const QByteArray bytes = ring.readAll();
        chitra::rec::finish();

        QSet<QString> secret; // each character, and the key that types it
        for (const QChar c : password + code) {
            secret << QString(c);
        }
        const auto isSecret = [&](const QString &key) { return secret.contains(key.section(u'+', -1)); };
        int inPassword = 0, inCode = 0, inAppleId = 0;
        QByteArray all;
        for (const QString &name : QDir(dir).entryList({"*.jsonl"}, QDir::Files)) {
            QFile f(QDir(dir).filePath(name));
            QVERIFY(f.open(QIODevice::ReadOnly));
            all += f.readAll();
        }
        for (const QByteArray &line : all.split('\n')) {
            const QJsonObject o = QJsonDocument::fromJson(line).object();
            if (o.value("ev").toString() != "input" || o.value("kind").toString() != "key")
                continue;
            const QString target = o.value("target").toString();
            const QString text = o.value("text").toString(), key = o.value("key").toString();
            QVERIFY2(!secret.contains(text) && !isSecret(key), line.constData());
            if (target.endsWith("passwordField")) {
                QVERIFY2(!o.contains("key") && !o.contains("text"), line.constData());
                ++inPassword;
            } else if (target.endsWith("twoFactorCodeField")) {
                QVERIFY2(!o.contains("key") && !o.contains("text"), line.constData());
                ++inCode;
            } else if (target.endsWith("appleIdField") && !text.isEmpty()) {
                ++inAppleId;
            }
        }
        QVERIFY(!all.contains(password.toUtf8()) && !all.contains(code.toUtf8()));
        QVERIFY2(inPassword >= password.size() && inCode >= code.size(),
                 qPrintable(QString("%1 %2").arg(inPassword).arg(inCode)));
        QCOMPARE(inAppleId, 18); // the recording ran, keys and all, outside the secrets

        // Nor are they among the texts the ring kept: its strings fill its last 1 MiB, in two
        // halves of [u32 length][UTF-8, padded to 4 bytes] entries.
        constexpr qsizetype arena = 1 << 20, half = arena / 2;
        QVERIFY(bytes.size() > arena);
        int strings = 0;
        for (qsizetype start : {bytes.size() - arena, bytes.size() - half}) {
            for (qsizetype at = start; at + 4 <= start + half;) {
                quint32 len = 0;
                std::memcpy(&len, bytes.constData() + at, 4);
                if (len == 0 || at + 4 + qsizetype(len) > start + half)
                    break;
                const QString text = QString::fromUtf8(bytes.constData() + at + 4, len);
                QVERIFY2(!secret.contains(text) && !isSecret(text), qPrintable(text));
                ++strings;
                at += 4 + ((len + 3) & ~3u);
            }
        }
        QVERIFY(strings > 0);
    }

    // What is typed into the sign-in and verification sheets reaches the sidecar as typed, by
    // Return and by the button, and an incomplete form sends nothing. Everything is synthetic.
    void signInAndCodeAreSentAsTyped_data() {
        QTest::addColumn<bool>("byButton");
        QTest::newRow("return") << false;
        QTest::newRow("button") << true;
    }

    void signInAndCodeAreSentAsTyped() {
        QFETCH(bool, byButton);
        UiHarness ui;
        const QString script = ui.dir.filePath("sidecar.py");
        QVERIFY(writeFile(script, "#!/usr/bin/env python3\n"
                                  "import json, sys\n"
                                  "def emit(obj):\n"
                                  "    print(json.dumps(obj), flush=True)\n"
                                  "answers = {'auth_resume': 'needs_login', 'auth_login': 'needs_2fa', 'auth_2fa': 'authenticated'}\n"
                                  "for line in sys.stdin:\n"
                                  "    msg = json.loads(line)\n"
                                  "    with open(__file__ + '.commands', 'a') as log:\n"
                                  "        log.write(line)\n"
                                  "    if msg.get('cmd') == 'hello':\n"
                                  "        emit({'event': 'hello', 'id': msg['id'], 'protocol': 8, 'ok': True})\n"
                                  "    elif msg.get('cmd') in answers:\n"
                                  "        emit({'event': 'auth_state', 'state': answers[msg['cmd']]})\n"));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("sign-in-typed", "en", false, seedMultiYearCatalog, script, true));
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        const auto sent = [&](const QString &cmd) {
            QList<QJsonObject> out;
            for (const QByteArray &line : fixtures::readFile(script + ".commands").split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("cmd").toString() == cmd)
                    out << o;
            }
            return out;
        };
        const auto submit = [&](const char *field, const char *button) {
            if (byButton) {
                click(ui.window, named(ui.root, button));
            } else {
                named(ui.root, field)->forceActiveFocus();
                pressKey(ui.window, Qt::Key_Return);
            }
        };

        auto *signIn = ui.window->findChild<QObject *>("signInDialog");
        QVERIFY(signIn && QMetaObject::invokeMethod(signIn, "open"));
        QTRY_VERIFY(signIn->property("opened").toBool());
        auto *sheet = named(ui.root, "signInSheet");
        auto *appleId = named(ui.root, "appleIdField");
        auto *password = named(ui.root, "passwordField");
        QVERIFY(sheet && appleId && password);
        QTRY_VERIFY(appleId->hasActiveFocus());
        settle(ui.window);

        const QString incomplete = QStringLiteral("Enter your Apple Account email and password.");
        submit("passwordField", "signInSubmitButton"); // nothing typed
        QCOMPARE(sheet->property("validationError").toString(), incomplete);
        QVERIFY(signIn->property("opened").toBool());
        appleId->forceActiveFocus();
        typeText(ui.window, "tester@example.com");
        QCOMPARE(sheet->property("validationError").toString(), QString()); // typing clears it
        submit("passwordField", "signInSubmitButton"); // no password
        QCOMPARE(sheet->property("validationError").toString(), incomplete);
        QVERIFY(signIn->property("opened").toBool());

        appleId->forceActiveFocus();
        pressKey(ui.window, Qt::Key_Return); // goes on to the password
        QVERIFY(password->hasActiveFocus());
        typeText(ui.window, "synthetic-secret");
        submit("passwordField", "signInSubmitButton");
        QTRY_VERIFY(!signIn->property("visible").toBool());
        QTRY_COMPARE(sent("auth_login").size(), 1);
        QCOMPARE(sent("auth_login").first().value("apple_id").toString(), QString("tester@example.com"));
        QCOMPARE(sent("auth_login").first().value("password").toString(), QString("synthetic-secret"));
        QCOMPARE(password->property("text").toString(), QString());

        // The sidecar asks for a code, and the second dialog opens by itself.
        auto *twoFactor = ui.window->findChild<QObject *>("twoFactorDialog");
        QTRY_VERIFY(twoFactor && twoFactor->property("opened").toBool());
        auto *codeSheet = named(ui.root, "twoFactorSheet");
        auto *code = named(ui.root, "twoFactorCodeField");
        QVERIFY(codeSheet && code);
        QTRY_VERIFY(code->hasActiveFocus());
        settle(ui.window);
        submit("twoFactorCodeField", "twoFactorSubmitButton");
        QCOMPARE(codeSheet->property("validationError").toString(), QString("Enter the 6-digit verification code."));
        QVERIFY(twoFactor->property("opened").toBool());
        code->forceActiveFocus();
        typeText(ui.window, "123456");
        submit("twoFactorCodeField", "twoFactorSubmitButton");
        QTRY_VERIFY(!twoFactor->property("visible").toBool());
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        // The empty forms sent nothing: these are all the sidecar ever got.
        QCOMPARE(sent("auth_2fa").size(), 1);
        QCOMPARE(sent("auth_2fa").first().value("code").toString(), QString("123456"));
        QCOMPARE(sent("auth_login").size(), 1);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void icloudAuthSyncBannerAndMediaBadges_data() {
        scrubberViewportAndReflow_data();
    }

    void icloudAuthSyncBannerAndMediaBadges() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir scriptDir;
        QVERIFY(scriptDir.isValid());
        const QString cmdLogPath = scriptDir.filePath("commands.jsonl");
        const QString mockPath = scriptDir.filePath("mock_sidecar.py");
        const QByteArray mockScript = QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "log_path = ") + QStringLiteral("\"%1\"\n").arg(cmdLogPath).toUtf8() + QByteArray(
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "resumes = 0\n"
            "for line in sys.stdin:\n"
            "    line = line.strip()\n"
            "    if not line:\n"
            "        continue\n"
            "    msg = json.loads(line)\n"
            "    with open(log_path, 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'auth_resume':\n"
            "        resumes += 1\n"
            "        if resumes == 1:\n"
            "            emit({'event': 'auth_state', 'state': 'needs_login'})\n"
            "        else:\n"
            "            emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com'})\n"
            "    elif cmd == 'auth_login':\n"
            "        emit({'event': 'auth_state', 'state': 'needs_2fa', 'apple_id': msg.get('apple_id', '')})\n"
            "    elif cmd == 'auth_2fa':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com'})\n"
            "        emit({'event': 'sync_progress', 'phase': 'crawl', 'synced': 50, 'total': 100})\n"
            "    elif cmd == 'sync_start':\n"
            "        if resumes == 1:\n"
            "            emit({'event': 'sync_progress', 'phase': 'crawl', 'synced': 50, 'total': 100})\n"
            "            emit({'event': 'auth_state', 'state': 'adp_blocked', 'hint': 'ADP blocks web access'})\n"
            "    elif cmd == 'sync_stop':\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 0, 'total': 0})\n"
            "    elif cmd == 'sign_out':\n"
            "        emit({'event': 'auth_state', 'state': 'needs_login'})\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n");
        QVERIFY(writeFile(mockPath, mockScript));
        QVERIFY(QFile::setPermissions(mockPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        auto seedBadges = [](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::SourceInfo source;
            source.sourceId = "icloud";
            source.kind = "icloud";
            source.label = "iCloud Photos";
            source.configJson = "{}";
            if (!db.upsertSource(source))
                return false;
            const QString pngPath = QDir(rootDir).filePath("sample.png");
            if (!saveSolidPng(pngPath, QColor("#208050")))
                return false;
            QVector<chitra::LightAsset> assets;
            chitra::LightAsset vid;
            vid.sourceId = source.sourceId;
            vid.assetId = "vid-1";
            vid.filename = "clip.mov";
            vid.localDay = 20261201;
            vid.captureEpochMs = 1796126400000LL;
            vid.flags = chitra::FlagVideo;
            vid.width = 96;
            vid.height = 72;
            assets.push_back(vid);

            // A favorite video with a known runtime: the widest badge text next to the heart.
            chitra::LightAsset timed = vid;
            timed.assetId = "vid-2";
            timed.filename = "long.mov";
            timed.captureEpochMs = 1796126350000LL;
            timed.flags = chitra::FlagVideo | chitra::FlagFavorite;
            assets.push_back(timed);

            chitra::LightAsset live;
            live.sourceId = source.sourceId;
            live.assetId = "live-1";
            live.filename = "live.heic";
            live.localDay = 20261201;
            live.captureEpochMs = 1796126300000LL;
            live.flags = chitra::FlagLivePhoto | chitra::FlagFavorite;
            live.width = 96;
            live.height = 72;
            assets.push_back(live);
            chitra::LightAsset still = live;
            still.assetId = "photo-1";
            still.filename = "still.heic";
            still.captureEpochMs -= 1000;
            still.flags = chitra::FlagNone;
            assets.push_back(still);
            if (!fixtures::seedAssets(db, source.sourceId, assets, {{live.assetId, pngPath}, {still.assetId, pngPath}}))
                return false;
            // The videos are not downloaded; only their thumbnails are cached.
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            for (const chitra::LightAsset &video : {vid, timed})
                if (cache.storeBytes(video.compositeKey(), chitra::CacheTier::Thumb, "png", fixtures::readFile(pngPath)).isEmpty())
                    return false;
            // Mark live-1 as is_live_photo=1 (as iCloud sidecar does in catalog.db) so the LIVE badge renders.
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw,
                                        "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 'live-1';"
                                        "UPDATE assets SET duration_ms = 3725000 WHERE asset_id = 'vid-2';",
                                        nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        };

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("workflow-icloud-" + QString::fromLatin1(QTest::currentDataTag()), language, light, seedBadges, mockPath, true));

        // Videos and Live Photos render different media glyphs; a plain photo has no badge at all.
        auto *vidTile = ui.visibleTile("icloud|vid-1");
        auto *liveTile = ui.visibleTile("icloud|live-1");
        QTRY_VERIFY(ui.visibleTile("icloud|vid-1") && ui.visibleTile("icloud|live-1"));
        vidTile = ui.visibleTile("icloud|vid-1");
        liveTile = ui.visibleTile("icloud|live-1");
        auto *glyphFont = ui.window->findChild<QObject *>("mediaGlyphFont");
        QVERIFY(glyphFont);
        QTRY_COMPARE(glyphFont->property("status").toInt(), 1);
        auto glyphPixels = [&](QQuickItem *tile) -> QImage {
            auto *glyph = named(tile, "tileMediaGlyph");
            if (!glyph || !glyph->isVisible())
                return {};
            const QRect rect = glyph->mapRectToScene(glyph->boundingRect()).toAlignedRect();
            return cropScene(grabScene(ui.window), rect);
        };
        QTRY_VERIFY(named(vidTile, "tileMediaGlyph"));
        QCOMPARE(named(vidTile, "tileMediaGlyph")->property("text").toString(), QString(QChar(0xe001)));
        QTRY_VERIFY(!glyphPixels(vidTile).isNull());
        auto glyphWhitePixels = [&](QQuickItem *tile) {
            const QImage pixels = glyphPixels(tile);
            int white = 0;
            for (int y = 0; y < pixels.height(); ++y)
                for (int x = 0; x < pixels.width(); ++x)
                    if (pixels.pixelColor(x, y).lightness() > 200)
                        ++white;
            return white;
        };
        QTRY_VERIFY2(glyphWhitePixels(vidTile) > 10, "video glyph must actually render white pixels");
        const auto videoPixels = glyphPixels(vidTile);
        QCOMPARE(named(liveTile, "tileMediaGlyph")->property("text").toString(), QString(QChar(0xe000)));
        QTRY_VERIFY(glyphWhitePixels(liveTile) > 10);
        QVERIFY(glyphPixels(liveTile) != videoPixels);
        ui.verifyTileRenderedColor("icloud|photo-1", [](const QColor &c) { return c.green() > c.red() * 2; }, "still photo");
        auto *photoTile = ui.visibleTile("icloud|photo-1");
        QVERIFY(photoTile);
        QVERIFY(named(photoTile, "tileMediaOverlay") && !named(photoTile, "tileMediaOverlay")->isVisible());
        QCOMPARE(named(photoTile, "tileMediaGlyph")->property("text").toString(), QString());
        QVERIFY(!named(photoTile, "tileFavoriteBadge"));
        const QString liveLabel = QCoreApplication::translate("Main", "LIVE");
        QVERIFY(findItem(liveTile, [&](QQuickItem *i) { return i->isVisible() && i->property("text").toString() == liveLabel; }));

        // A video with a known runtime shows it beside its glyph, bottom-left,
        // inside the tile and clear of the favorite heart in the bottom-right corner.
        QTRY_VERIFY(ui.visibleTile("icloud|vid-2"));
        auto *timedTile = ui.visibleTile("icloud|vid-2");
        auto *runtimeBadge = named(timedTile, "tileKindBadge");
        QVERIFY(runtimeBadge && runtimeBadge->isVisible());
        QCOMPARE(runtimeBadge->property("badgeText").toString(), QString("1:02:05"));
        QVERIFY(findItem(runtimeBadge, [](QQuickItem *i) { return i->property("text").toString() == "1:02:05"; }));
        QVERIFY(!named(vidTile, "tileKindBadge")->isVisible());
        const QRectF tileRect = timedTile->mapRectToScene(timedTile->boundingRect());
        const QRectF badgeRect = runtimeBadge->mapRectToScene(runtimeBadge->boundingRect());
        QVERIFY2(tileRect.contains(badgeRect), "runtime badge is clipped by its tile");
        QCOMPARE(badgeRect.center().x() < tileRect.center().x(), language != "ar");
        QVERIFY(badgeRect.center().y() > tileRect.center().y());
        auto *heart = findItem(timedTile, [](QQuickItem *i) { return i->isVisible() && i->property("text").toString() == QStringLiteral("♥"); });
        QVERIFY(heart);
        QVERIFY(!badgeRect.intersects(heart->mapRectToScene(heart->boundingRect())));

        // The box behind a badge lets 45% of the photo through, and has the desktop's corners.
        auto *box = named(timedTile, "tileMediaOverlay");
        QVERIFY(box);
        QCOMPARE(box->property("radius").toReal(), qMin(box->height() / 2, qreal(ui.theme->radius())));
        const QPoint boxTop = box->mapToScene(QPointF(box->width() / 2, 0)).toPoint();
        const auto greenAt = [&](int dy) {
            return cropScene(grabScene(ui.window), QRect(boxTop + QPoint(0, dy), QSize(1, 1))).pixelColor(0, 0).green();
        };
        QTRY_VERIFY2(qAbs(greenAt(1) - greenAt(-3) * 0.45) < 4,
                     qPrintable(QStringLiteral("%1 on %2").arg(greenAt(1)).arg(greenAt(-3))));

        // The heart is white with a dark edge, on the photo itself: no disc fills its corners.
        auto *liveHeart = named(liveTile, "tileFavoriteBadge");
        QVERIFY(liveHeart);
        const QRectF heartRect = liveHeart->mapRectToScene(QRectF(0, 0, liveHeart->width(), liveHeart->height()));
        QVERIFY(liveTile->mapRectToScene(liveTile->boundingRect()).contains(heartRect));
        const auto heartPixels = [&] {
            const QImage pixels = cropScene(grabScene(ui.window), heartRect.toAlignedRect());
            int white = 0, dark = 0, photo = 0;
            for (int y = 0; y < pixels.height(); ++y) {
                for (int x = 0; x < pixels.width(); ++x) {
                    const QColor c = pixels.pixelColor(x, y);
                    white += c.lightness() > 200;
                    dark += c.green() < 0x60;
                    photo += c.green() > 0x70 && c.red() < 0x40;
                }
            }
            return white > 20 && dark > 10 && photo > 150;
        };
        QTRY_VERIFY(heartPixels());
        if (isOffscreenPlatform()) {
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->resize(QSize(760, 540));
            ui.window->update();
            QVERIFY(rendered.wait(2000));
            QTRY_COMPARE(ui.window->size(), QSize(760, 540));
            QTRY_COMPARE(ui.root->width(), qreal(760));
            QTRY_VERIFY(ui.visibleTile("icloud|vid-2"));
            auto *narrowTile = ui.visibleTile("icloud|vid-2");
            auto *overlay = named(narrowTile, "tileMediaOverlay");
            QVERIFY(overlay);
            const QRectF narrowRect = narrowTile->mapRectToScene(narrowTile->boundingRect());
            const QRectF overlayRect = overlay->mapRectToScene(overlay->boundingRect());
            QVERIFY(narrowRect.contains(overlayRect));
            auto *narrowHeart = findItem(narrowTile, [](QQuickItem *i) { return i->isVisible() && i->property("text").toString() == QStringLiteral("♥"); });
            QVERIFY(narrowHeart);
            QVERIFY(!overlayRect.intersects(narrowHeart->mapRectToScene(narrowHeart->boundingRect())));
            QTRY_VERIFY(glyphWhitePixels(narrowTile) > 10);
            QTRY_VERIFY(ui.visibleTile("icloud|vid-1") && glyphWhitePixels(ui.visibleTile("icloud|vid-1")) > 10);
            ui.verifyTileRenderedColor("icloud|live-1", [](const QColor &c) { return c.green() > c.red() * 2; }, "Live Photo after resize");
            QTRY_VERIFY(ui.visibleTile("icloud|live-1") && glyphWhitePixels(ui.visibleTile("icloud|live-1")) > 10);

            // Compact tiles drop runtime labels but keep LIVE: the glyph alone only says "photo".
            auto *gridArea = named(ui.root, "gridArea");
            QVERIFY(gridArea);
            for (int i = 0; i < 12 && gridArea->property("chromeTier").toInt() != 1; ++i)
                pressChar(ui.window, '-');
            QCOMPARE(gridArea->property("chromeTier").toInt(), 1);
            QTRY_VERIFY(ui.visibleTile("icloud|live-1") && ui.visibleTile("icloud|photo-1"));
            QTRY_VERIFY(findItem(ui.visibleTile("icloud|live-1"), [&](QQuickItem *i) {
                return i->isVisible() && i->property("text").toString() == liveLabel;
            }));
            QVERIFY(!named(ui.visibleTile("icloud|photo-1"), "tileMediaOverlay")->isVisible());
            pressChar(ui.window, '0');
            QTRY_COMPARE(gridArea->property("currentTileZoom").toReal(), 1.0);
        }
        QVERIFY(ui.snapshot("media-badges"));

        // 1. Mock starts in needs_login -> the popup offers a prominent Sign In action.
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        auto *statusButton = named(ui.root, "syncStatusButton");
        auto *syncDetails = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(statusButton && syncDetails);
        click(ui.window, statusButton);
        QTRY_VERIFY(syncDetails->property("opened").toBool());
        auto *bannerBtn = named(ui.root, "syncAttentionAction");
        QVERIFY(bannerBtn && bannerBtn->isVisible());

        // 2. Sign In closes the menu and opens signInDialog; fill fields and accept.
        waitForPlaced(ui.window, bannerBtn);
        click(ui.window, bannerBtn);
        auto *signInDialog = ui.window->findChild<QObject *>("signInDialog");
        QVERIFY(signInDialog);
        QTRY_VERIFY(signInDialog->property("opened").toBool());
        auto *appleIdField = named(ui.root, "appleIdField");
        auto *passwordField = named(ui.root, "passwordField");
        QVERIFY(appleIdField && passwordField);
        appleIdField->setProperty("text", "qa@example.com");
        passwordField->setProperty("text", "synthetic-secret");
        QMetaObject::invokeMethod(signInDialog, "accept");

        // 3. Mock responds needs_2fa -> twoFactorDialog auto-opens -> fill 6-digit code & accept.
        auto *twoFaDialog = ui.window->findChild<QObject *>("twoFactorDialog");
        QVERIFY(twoFaDialog);
        QTRY_COMPARE(ui.backend->authState(), QString("needs_2fa"));
        QTRY_VERIFY(twoFaDialog->property("opened").toBool());
        auto *codeField = named(ui.root, "twoFactorCodeField");
        QVERIFY(codeField);
        codeField->setProperty("text", "123456");
        QMetaObject::invokeMethod(twoFaDialog, "accept");

        // 4. Mock emits authenticated; sync_start reports progress and blocked access.
        QTRY_VERIFY(!twoFaDialog->property("visible").toBool());
        QTRY_COMPARE(ui.backend->authState(), QString("adp_blocked"));
        click(ui.window, statusButton);
        QTRY_VERIFY(syncDetails->property("opened").toBool());
        QVERIFY(bannerBtn->isVisible());
        QCOMPARE(bannerBtn->property("text").toString(), QCoreApplication::translate("Main", "Retry"));
        {
            QSignalSpy bannerRendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(bannerRendered.wait(2000));
        }
        QVERIFY(ui.snapshot("adp-banner"));

        // 5. Retry closes the popup and recovers without leaving focus in the closing menu.
        click(ui.window, bannerBtn);
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(!syncDetails->property("visible").toBool());

        // 5b. Pause Sync: the sidebar button stops the running crawl (the ring goes away and
        //     the status says so), and Shift+R resumes it with a new incremental sync.
        const auto sidecarCommands = [&cmdLogPath](const QString &cmd) {
            QFile f(cmdLogPath);
            if (!f.open(QIODevice::ReadOnly))
                return -1;
            return int(QString::fromUtf8(f.readAll()).count("\"" + cmd + "\""));
        };
        auto *pauseBtn = named(ui.root, "syncPauseButton");
        auto *syncLabel = named(ui.root, "syncHeader");
        QVERIFY(pauseBtn && syncLabel);
        QTRY_VERIFY(named(ui.root, "syncRing"));
        // The retry's auth_state reaches QML before the subprocess necessarily
        // reads/logs the resulting sync_start. A hidden banner isn't its ack.
        // Await both intended starts (2FA and retry) before testing pause.
        constexpr int syncStarts = 2;
        QTRY_COMPARE(sidecarCommands("sync_start"), syncStarts);
        click(ui.window, pauseBtn);
        QVERIFY(ui.backend->syncPaused());
        QTRY_COMPARE(sidecarCommands("sync_stop"), 1);
        QTRY_VERIFY(!named(ui.root, "syncRing"));
        QTRY_COMPARE(syncLabel->property("statusText").toString(), QCoreApplication::translate("SyncStatus", "Sync paused"));
        QVERIFY(pauseBtn->isVisible());
        // Neither focus nor R starts a sync while paused.
        pressChar(ui.window, 'R');
        {
            QSignalSpy pausedRendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(pausedRendered.wait(2000));
        }
        QVERIFY(ui.snapshot("sync-paused"));
        QCOMPARE(sidecarCommands("sync_start"), syncStarts);

        pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
        QVERIFY(!ui.backend->syncPaused());
        QTRY_COMPARE(sidecarCommands("sync_start"), syncStarts + 1);
        QTRY_COMPARE(syncLabel->property("statusText").toString(), QCoreApplication::translate("Main", "iCloud connected"));

        // 6. Sign out from the cloud's popover (signOutAsksAboutTheLibrary covers the dialog).
        click(ui.window, named(ui.root, "syncStatusButton"));
        QTRY_VERIFY(syncDetails && syncDetails->property("opened").toBool());
        click(ui.window, syncDetails->findChild<QQuickItem *>("signOutAction"));
        auto *signOutDialog = ui.window->findChild<QObject *>("signOutDialog");
        QTRY_VERIFY(signOutDialog && signOutDialog->property("opened").toBool());
        click(ui.window, named(ui.root, "signOutConfirmButton"));
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        QTRY_VERIFY(!signOutDialog->property("visible").toBool());

        // Verify mock sidecar actually observed the full JSONL command sequence.
        QTRY_COMPARE(sidecarCommands("sign_out"), 1);
        QFile logFile(cmdLogPath);
        QVERIFY(logFile.open(QIODevice::ReadOnly));
        const QString cmds = QString::fromUtf8(logFile.readAll());
        QVERIFY2(cmds.contains("\"auth_login\""), qPrintable(cmds));
        QVERIFY2(cmds.contains("\"auth_2fa\""), qPrintable(cmds));
        QVERIFY2(cmds.contains("\"auth_resume\""), qPrintable(cmds));
        QVERIFY2(cmds.contains("\"sign_out\""), qPrintable(cmds));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #335: a sync that couldn't read everything runs again by itself, so only the cloud's menu says so.
    // One that could, says when that was.
    void menuSaysHowTheLastSyncWent() {
        QTemporaryDir script;
        const auto state = [&](const QJsonArray &events) {
            return syncStatusState(script.path(), "authenticated", "idle", false, 0, {{"events", events}});
        };
        QVERIFY(state({}));
        UiHarness ui;
        QVERIFY(ui.init("sync-outcome", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, named(ui.root, "syncStatusButton"));
        QTRY_VERIFY(popup->property("opened").toBool());
        auto *menu = popup->property("contentItem").value<QQuickItem *>();
        const auto shown = [&] {
            QStringList out{named(ui.root, "syncHeader")->property("coreState").toString()};
            for (const char *name : {"syncStatusLabel", "syncCheckedLabel", "syncDetailLabel"}) {
                if (auto *label = named(menu, name); label && label->isVisible())
                    out << label->property("text").toString();
            }
            return out;
        };
        QTRY_COMPARE(shown(), QStringList({"connected", "iCloud connected"})); // it doesn't know yet

        QVERIFY(state({QJsonObject{{"event", "error"}, {"code", "network"}, {"reason", "sync_failed"}, {"message", "HTTP 503 from ckdatabasews"}},
                       QJsonObject{{"event", "sync_outcome"}, {"ok", false}}}));
        ui.backend->refreshNow();
        QTRY_COMPARE(shown(), QStringList({"connected", "Couldn’t finish syncing", "Will retry at the next sync"}));
        QCOMPARE(ui.backend->errorMessage(), QString());
        QVERIFY(ui.backend->debugLogs().join('\n').contains("HTTP 503"));
        settle(ui.window);
        ui.snapshot("failed");

        QVERIFY(state({QJsonObject{{"event", "sync_outcome"}, {"ok", true}}}));
        ui.backend->refreshNow();
        QTRY_COMPARE(shown(), QStringList({"connected", "Up to date", "Checked just now"}));
        settle(ui.window);
        ui.snapshot("current");

        // Another account's library takes its place, without a sign-out in between: nothing is known of that one.
        for (const char *other : {"account_mismatch", "clearing_library"}) {
            ui.backend->refreshNow();
            QTRY_COMPARE(ui.backend->syncOutcome(), QString("ok"));
            QVERIFY(syncStatusState(script.path(), "authenticated", "idle", false, 0,
                                    {{"events", QJsonArray{QJsonObject{{"event", "auth_state"}, {"state", other}}}}}));
            ui.backend->refreshNow();
            QTRY_COMPARE(ui.backend->syncOutcome(), QString());
            QVERIFY(!ui.backend->syncedAt().isValid());
            QVERIFY(state({QJsonObject{{"event", "auth_state"}, {"state", "authenticated"}},
                           QJsonObject{{"event", "sync_outcome"}, {"ok", true}}}));
            ui.backend->retryAuth();
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void syncDetailsPopupFitsWindow_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QSize>("windowSize");
        for (const char *lang : {"en", "ar"}) {
            QTest::addRow("%s-720x480", lang) << QString(lang) << QSize(720, 480);
            QTest::addRow("%s-2080x1386", lang) << QString(lang) << QSize(2080, 1386);
        }
    }
    void syncDetailsPopupFitsWindow() {
        QFETCH(QString, language);
        QFETCH(QSize, windowSize);
        QTemporaryDir script;
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("sync-popup-fit-%1-%2").arg(language).arg(windowSize.width()),
                        language, false, seedICloudLibrary, signOutSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        ui.window->resize(windowSize);
        QTRY_COMPARE(ui.root->size().toSize(), windowSize);
        settle(ui.window);
        click(ui.window, named(ui.root, "syncStatusButton"));
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(popup);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_COMPARE(popup->property("scale").toReal(), 1.0);
        settle(ui.window);
        auto *content = qobject_cast<QQuickItem *>(popup->property("contentItem").value<QObject *>());
        auto *background = qvariant_cast<QQuickItem *>(popup->property("background"));
        QVERIFY(content && background);
        QCOMPARE(content->objectName(), QString("syncDetailsFlick"));
        const QRectF winRect(0, 0, windowSize.width(), windowSize.height());
        const QRectF popupRect = background->mapRectToScene(background->boundingRect());
        QVERIFY2(winRect.adjusted(-0.5, -0.5, 0.5, 0.5).contains(popupRect),
                 qPrintable(QStringLiteral("popup %1,%2 %3x%4 outside %5x%6")
                                .arg(popupRect.x()).arg(popupRect.y()).arg(popupRect.width()).arg(popupRect.height())
                                .arg(windowSize.width()).arg(windowSize.height())));
        const qreal minWidth = windowSize.width() >= 2000 ? 250.0 : 190.0;
        QVERIFY2(popup->property("width").toReal() >= minWidth, qPrintable(QString::number(popup->property("width").toReal())));
        QVERIFY2(popupRect.height() <= windowSize.height() - 60.0, qPrintable(QString::number(popupRect.height())));
        // MenuAction backgrounds/focus borders must stay unclipped horizontally inside detailsFlick.
        auto *refreshAction = named(content, "syncRefreshAction");
        QVERIFY(refreshAction && refreshAction->isVisible());
        const QRectF flickRect = content->mapRectToScene(content->boundingRect());
        const QRectF actionRect = refreshAction->mapRectToScene(refreshAction->boundingRect());
        QVERIFY2(flickRect.left() - 0.5 <= actionRect.left() && actionRect.right() <= flickRect.right() + 0.5,
                 qPrintable(QStringLiteral("action [%1,%2] clipped by flick [%3,%4]")
                                .arg(actionRect.left()).arg(actionRect.right())
                                .arg(flickRect.left()).arg(flickRect.right())));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popup->property("opened").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void syncDetailsPopupOverflowScrolls_data() {
        QTest::addColumn<QString>("language");
        QTest::addRow("en") << QString("en");
        QTest::addRow("ar") << QString("ar");
    }
    void syncDetailsPopupOverflowScrolls() {
        QFETCH(QString, language);
        QTemporaryDir script;
        const QJsonObject more{
            {"background", QJsonObject{{"phase", "details"}, {"done", 12}, {"total", 500}}},
            {"events", QJsonArray{
                QJsonObject{{"event", "album_waiting"}, {"count", 3}, {"album_ids", QJsonArray{"ALB1"}}},
                QJsonObject{{"event", "sync_outcome"}, {"ok", false}},
            }},
        };
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle", false, 0, more));
        const auto seed = [](const QString &dataDir, const QString &rootDir) {
            return seedICloudLibrary(dataDir, rootDir)
                && execCatalog(dataDir,
                               "INSERT INTO upload_queue (upload_id, path, state, error_code, created_ms) VALUES"
                               " (1, '/nowhere/a.jpg', 'queued', '', 1),"
                               " (2, '/nowhere/fail-1.jpg', 'failed', 'too_large', 2),"
                               " (3, '/nowhere/fail-2.jpg', 'failed', 'too_large', 3),"
                               " (4, '/nowhere/fail-3.jpg', 'failed', 'too_large', 4),"
                               " (5, '/nowhere/fail-4.jpg', 'failed', 'too_large', 5),"
                               " (6, '/nowhere/fail-5.jpg', 'failed', 'too_large', 6);");
        };
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("sync-popup-overflow-%1").arg(language),
                        language, false, seed, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *uploads = ui.backend->property("uploads").value<QObject *>();
        QVERIFY(uploads);
        QTRY_COMPARE(uploads->property("failedCount").toInt(), 5);
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->waitingAlbumAdds(), 3);
        ui.window->resize(720, 480);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        settle(ui.window);

        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        auto *scroller = ui.window->findChild<QObject *>("syncDetailsWheelScroller");
        auto *signOutDialog = ui.window->findChild<QObject *>("signOutDialog");
        QVERIFY(status && popup && scroller && signOutDialog);

        // Wheel flow: verify overflow, scroll with window-level wheel events, and click Sign Out.
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_COMPARE(popup->property("scale").toReal(), 1.0);
        settle(ui.window);
        auto *flick = qobject_cast<QQuickItem *>(popup->property("contentItem").value<QObject *>());
        auto *background = qvariant_cast<QQuickItem *>(popup->property("background"));
        QVERIFY(flick && background);
        const QRectF winRect(0, 0, 720, 480);
        const QRectF popupRect = background->mapRectToScene(background->boundingRect());
        QVERIFY2(winRect.adjusted(-0.5, -0.5, 0.5, 0.5).contains(popupRect),
                 qPrintable(QStringLiteral("popup %1,%2 %3x%4 outside 720x480")
                                .arg(popupRect.x()).arg(popupRect.y()).arg(popupRect.width()).arg(popupRect.height())));
        QVERIFY2(flick->property("contentHeight").toReal() > flick->height() + 20.0,
                 qPrintable(QStringLiteral("contentHeight=%1 height=%2")
                                .arg(flick->property("contentHeight").toReal()).arg(flick->height())));
        auto *firstAction = named(flick, "cancelWaitingAddsAction");
        auto *lastAction = named(flick, "signOutAction");
        QVERIFY(firstAction && firstAction->isVisible() && lastAction && lastAction->isVisible());
        const auto flickRect = [&] { return flick->mapRectToScene(flick->boundingRect()); };
        const auto inView = [&](QQuickItem *item) {
            return flickRect().adjusted(-0.5, -0.5, 0.5, 0.5).contains(item->mapRectToScene(item->boundingRect()));
        };
        QVERIFY(inView(firstAction));
        QVERIFY2(lastAction->mapRectToScene(lastAction->boundingRect()).bottom() > flickRect().bottom() + 1.0,
                 "signOutAction should start clipped below the viewport on crowded 720x480");
        for (int i = 0; i < 20 && !inView(lastAction); ++i) {
            wheel(ui.window, flick, -120);
            QTRY_VERIFY(scrollStopped(scroller));
            settle(ui.window);
        }
        QVERIFY(flick->property("contentY").toReal() > 0.0);
        QVERIFY(inView(lastAction));
        click(ui.window, lastAction);
        QTRY_VERIFY(signOutDialog->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!signOutDialog->property("visible").toBool());

        // Keyboard flow: reopen resets scroll, End reveals Sign Out, Home returns to first action.
        status->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_COMPARE(popup->property("scale").toReal(), 1.0);
        settle(ui.window);
        QCOMPARE(flick->property("contentY").toReal(), 0.0);
        QTRY_VERIFY(firstAction->hasActiveFocus());
        QVERIFY(inView(firstAction));
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(lastAction->hasActiveFocus());
        QTRY_VERIFY(flick->property("contentY").toReal() > 0.0);
        QTRY_VERIFY(inView(lastAction));
        pressKey(ui.window, Qt::Key_Home);
        QTRY_VERIFY(firstAction->hasActiveFocus());
        QTRY_VERIFY(inView(firstAction));
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(lastAction->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(signOutDialog->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!signOutDialog->property("visible").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS(SyncUiTests)

#include "ui_tests_sync.moc"
