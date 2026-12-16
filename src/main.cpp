// chitra — Unofficial iCloud Photos client for Linux.

#include <QDir>
#include <QGuiApplication>
#include <QIcon>
#include <QKeySequence>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>


#include "backend.h"
#include "benchprobe.h"
#include "cli.h"
#include "guiwatchdog.h"
#include "memorytuning.h"
#include "singleinstance.h"
#include "theme.h"
#include "translator.h"

int main(int argc, char *argv[]) {
    // Before any thread exists, so every arena uses the same threshold (F0.8c).
    chitra::memory::tuneAllocator();

    // bin/bench counts objects and SQL statements from the very first one.
    if (qEnvironmentVariableIsSet("CHITRA_BENCH"))
        chitra::bench::installEarly();

    // Handle headless commands before QGuiApplication connects to a display.
    if (cli::isCliInvocation(argc, argv))
        return cli::run(argc, argv);

    // Qt consumes the compositor's activation token while starting up; keep it to hand on.
    const QString activationToken = qEnvironmentVariable("XDG_ACTIVATION_TOKEN");

    chitra::GuiApplication app(argc, argv);
    app.setApplicationName("chitra");
    app.setApplicationVersion(QStringLiteral(CHITRA_VERSION));

    // Matches the window to chitra.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon. The compiled-in copy covers
    // a run from build/, and needs qt6-svg's icon engine.
    app.setDesktopFileName("chitra");
    app.setWindowIcon(QIcon::fromTheme("chitra", QIcon(":/chitra.svg")));

    // One window per catalog: a later launch hands its files over and exits (F0.5).
    chitra::SingleInstance instance;
    if (!instance.claim()
        && chitra::SingleInstance::forward(
            chitra::urisFromArguments(app.arguments().mid(1), QDir::currentPath()), activationToken))
        return 0;

    QQuickStyle::setStyle("Material");

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    chitra::Backend backend;

    QQmlApplicationEngine engine;
    engine.addImageProvider(QStringLiteral("chitra"), backend.createImageProvider());
    engine.addImageProvider(QStringLiteral("maptile"), backend.createMapTileProvider());
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    QObject::connect(&translator, &Translator::changed, &backend, &chitra::Backend::reformatDates);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    // A second launch brings this window forward (on Wayland, with the launcher's token).
    if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst())) {
        QObject::connect(&instance, &chitra::SingleInstance::activateRequested, window,
                         [window](const QString &token) {
                             if (!token.isEmpty())
                                 qputenv("XDG_ACTIVATION_TOKEN", token.toUtf8());
                             if (window->visibility() == QWindow::Minimized)
                                 window->showNormal();
                             else
                                 window->show();
                             window->raise();
                             window->requestActivate();
                         });
    }

    // Refresh on window focus (debounced inside Backend).
    if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst())) {
        QObject::connect(window, &QWindow::activeChanged, &backend, [window, &backend] {
            if (window->isActive())
                backend.onWindowActivated();
        });
        // A hidden or minimized window gives back its decoded images and free heap (F0.8c).
        QObject::connect(window, &QWindow::visibilityChanged, &backend, [&backend](QWindow::Visibility v) {
            if (v == QWindow::Hidden || v == QWindow::Minimized)
                backend.releaseMemory();
        });
    }

    // bin/bench sets CHITRA_BENCH to script the window and write metrics;
    // without it, this one lookup is all the instrumentation costs.
    if (qEnvironmentVariableIsSet("CHITRA_BENCH"))
        chitra::bench::install(engine, backend);

    // `omarchy agent look app` runs the app offscreen with these set, to see
    // the window without a display: size it to OMARCHY_LOOK_SIZE when given,
    // press the keys in OMARCHY_LOOK_KEYS through the window's Shortcuts,
    // save it once it has settled, and quit.
    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, key = QKeySequence(keys[i])] {
                for (QObject *shortcut : engine.rootObjects().constFirst()->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") != 0
                        || !shortcut->property("enabled").toBool())
                        continue;
                    bool matched = QKeySequence(shortcut->property("sequence").toString()) == key;
                    if (!matched) {
                        for (const QVariant &seq : shortcut->property("sequences").toList()) {
                            if (seq.metaType().id() == QMetaType::Int) {
                                const auto bindings = QKeySequence::keyBindings(
                                    static_cast<QKeySequence::StandardKey>(seq.toInt()));
                                if (bindings.contains(key)) {
                                    matched = true;
                                    break;
                                }
                            } else if (QKeySequence(seq.toString()) == key) {
                                matched = true;
                                break;
                            }
                        }
                    }
                    if (matched) {
                        QMetaObject::invokeMethod(shortcut, "activated");
                        break;
                    }
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [&engine, shot] {
            if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()))
                window->grabWindow().save(shot);
            QCoreApplication::quit();
        });
    }

    // Debug builds enable the >16 ms GUI-thread watchdog (no-op in Release).
    chitra::GuiWatchdog::install();

    const int rc = app.exec();
    chitra::GuiWatchdog::uninstall();
    backend.detachImageProvider();
    backend.detachMapTileProvider();
    return rc;
}
