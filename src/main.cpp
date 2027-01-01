// chitra — Unofficial iCloud Photos client for Linux.

#include <QDir>
#include <QGuiApplication>
#include <QIcon>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLoggingCategory>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QTimer>
#include <QUrl>

#include <cstdio>
#include <memory>
#include <optional>


#include "backend.h"
#include "benchprobe.h"
#include "cli.h"
#include "demo.h"
#include "guiwatchdog.h"
#include "indexjob.h"
#include "maptileprovider.h"
#include "memorytuning.h"
#include "peoplecontroller.h"
#include "photocorners.h"
#include "quitsignals.h"
#include "recorder.h"
#include "recordprobe.h"
#include "searchcontroller.h"
#include "singleinstance.h"
#include "theme.h"
#include "thumbimageprovider.h"
#include "translator.h"

int main(int argc, char *argv[]) {
    // The recording's main milestone, when diagnostics.record turns it on: one clock read.
    chitra::rec::markMainEntry();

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

    // Matches the window to chitra.desktop, so the compositor (Wayland app_id), the
    // launcher and the desktop portal know the app. Set before the app exists: a platform
    // theme can call the portal while it is constructed, and the portal refuses an app ID
    // after a connection's first call.
    QGuiApplication::setDesktopFileName("chitra");
    chitra::GuiApplication app(argc, argv);
    app.setApplicationName("chitra");
    app.setApplicationVersion(QStringLiteral(CHITRA_VERSION));
    chitra::quitOnSignals();

    // Demo mode (#178) lives in a temporary folder of its own; declared before Backend so
    // it outlives everything that writes there, and goes (with the folder) last.
    const QStringList arguments = app.arguments();
    std::unique_ptr<chitra::demo::Session> demo;
    chitra::Backend::Options options;
    if (arguments.contains(QStringLiteral("--demo"))) {
        // Built from scratch: the demo reads nothing of the real library, not even its settings.
        const QString sample = chitra::demo::findSampleLibrary(QCoreApplication::applicationDirPath());
        demo = std::make_unique<chitra::demo::Session>();
        QString demoFailure;
        if (demo->start(sample, &demoFailure)) {
            options.demo = true;
            options.sampleLibrary = sample;
            options.dataDir = demo->dataDir();
            options.cacheDir = demo->cacheDir();
            // No sidecar, so no Apple and no iCloud writes; the map stays on its offline basemap.
            options.autoStartICloud = false;
            // Its towns are named in its copy of the catalog, as the library's are: search finds them too.
            options.nameTowns = true;
            // A demo slideshow keeps the screen awake, and Open with works, like any other.
            const chitra::Backend::Options normal = chitra::Backend::defaultOptions();
            options.portalService = normal.portalService;
            options.handoutDir = normal.handoutDir;
        } else {
            // Never fall back to the real library: `--demo` promises to touch nothing of it.
            std::fprintf(stderr, "chitra: %s\n", qPrintable(demoFailure));
            return 1;
        }
    }

    // The compiled-in copy covers a run from build/, and needs qt6-svg's icon engine.
    app.setWindowIcon(QIcon::fromTheme("chitra", QIcon(":/chitra.svg")));

    // Leaving or entering the demo, or Retry under another Chitra window (#729), starts the next Chitra
    // once this one has stopped. Declared before SingleInstance, Backend and the engine, so it runs after
    // the window, Backend and its sidecar are gone and the name is free; before the demo, which still
    // owns the folder.
    struct Relaunch {
        std::optional<QStringList> arguments;
        QProcessEnvironment environment;
        ~Relaunch() {
            if (!arguments)
                return;
            QProcess next;
            next.setProgram(QCoreApplication::applicationFilePath());
            next.setArguments(*arguments);
            next.setProcessEnvironment(environment);
            if (!next.startDetached())
                std::fprintf(stderr, "chitra: could not start %s\n", qPrintable(next.program()));
        }
    } relaunch;

    // One window per catalog: a later launch hands its files over and exits (F0.5).
    // A demo (#178) has a throwaway catalog of its own, so it neither claims the real
    // library's name nor forwards to it: each demo is its own window.
    std::unique_ptr<chitra::SingleInstance> instance;
    if (!demo) {
        instance = std::make_unique<chitra::SingleInstance>();
        if (!instance->claim()
            && chitra::SingleInstance::forward(
                chitra::urisFromArguments(app.arguments().mid(1), QDir::currentPath()), activationToken))
            return 0;
    }

    // Qt's ffmpeg plugin dumps every clip it opens to stderr, creation time and location
    // included, while this category is at info (#479). A rule only: nothing of the video
    // stack loads here, and QT_LOGGING_RULES still overrides it.
    QLoggingCategory::setFilterRules(QStringLiteral("qt.multimedia.ffmpeg.mediadataholder.info=false"));

    QQuickStyle::setStyle("Material");

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;

    if (!demo) {
        options = chitra::Backend::defaultOptions();
        options.openSignIn = arguments.contains(QStringLiteral("--sign-in"));
    }
    options.arguments = arguments.mid(1);
    chitra::Backend backend(options);
    QObject::connect(&backend, &chitra::Backend::relaunchRequested, &app, [&relaunch, &demo](const QStringList &args) {
        relaunch.arguments = args;
        // Leaving the demo starts normal Chitra with the environment it had before the demo.
        relaunch.environment = demo ? demo->normalEnvironment() : QProcessEnvironment::systemEnvironment();
        QCoreApplication::quit();
    });
    // diagnostics.record: stopped (its last lines written) once the window is gone and
    // before Backend goes. Off, nothing starts and finish() has nothing to do.
    chitra::rec::startIfWanted(backend);
    const auto stopRecording = qScopeGuard([] { chitra::rec::finish(); });

    QQmlApplicationEngine engine;
    engine.addImageProvider(QStringLiteral("chitra"), backend.createImageProvider());
    engine.addImageProvider(QStringLiteral("corners"), new PhotoCornersProvider);
    engine.addImageProvider(QStringLiteral("maptile"), backend.createMapTileProvider());
    engine.addImageProvider(QStringLiteral("face"), backend.createFaceImageProvider());
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    QObject::connect(&translator, &Translator::changed, &backend, &chitra::Backend::reformatDates);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;
    if (chitra::rec::on())
        chitra::rec::install(engine, backend);

    // A second launch brings this window forward (on Wayland, with the launcher's token).
    if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && instance) {
        QObject::connect(instance.get(), &chitra::SingleInstance::activateRequested, window,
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

    if (instance) {
        backend.serve(instance.get());
        // What this launch was asked to show, when no running instance could take it.
        backend.openUris(chitra::urisFromArguments(arguments.mid(1), QDir::currentPath()));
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
    // press the keys in OMARCHY_LOOK_KEYS (through the window's Shortcuts where one has the key),
    // save it once it has settled, and quit.
    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        // bin/qa shot: a sidebar view that no key opens (Recently Deleted, Edited, a media type).
        if (const QString view = qEnvironmentVariable("CHITRA_LOOK_VIEW"); !view.isEmpty())
            backend.setView(view);
        // Or an album, as source/id, once the list has its title; the keys come after it.
        if (const QString album = qEnvironmentVariable("CHITRA_LOOK_ALBUM"); !album.isEmpty()) {
            QTimer::singleShot(400, &app, [&backend, album] {
                backend.openAlbum(album.section(u'/', 0, 0), album.section(u'/', 1));
            });
        }
        // A search, as if typed and entered, whose best matches are checked (#994) when that is asked too.
        if (qEnvironmentVariableIsSet("CHITRA_LOOK_CHECK"))
            backend.search()->setChecking(true);
        if (const QString search = qEnvironmentVariable("CHITRA_LOOK_SEARCH"); !search.isEmpty())
            backend.search()->run(search);
        // Typed in the search field, and not entered (#566).
        if (const QString typed = qEnvironmentVariable("CHITRA_LOOK_TYPE"); !typed.isEmpty()) {
            QTimer::singleShot(800, &app, [&engine, typed] {
                QObject *window = engine.rootObjects().constFirst();
                QMetaObject::invokeMethod(window, "focusSearch");
                for (const QChar c : typed) {
                    QKeyEvent key(QEvent::KeyPress, 0, Qt::NoModifier, QString(c));
                    QCoreApplication::sendEvent(window, &key);
                }
            });
        }
        // Looking at photos, for its progress (the stand-in worker of bin/qa shot).
        if (qEnvironmentVariableIsSet("CHITRA_LOOK_INDEX")) {
            chitra::IndexJob *job = backend.indexJob();
            QObject::connect(job, &chitra::IndexJob::planChanged, job, [job] { job->start(); });
            job->check(QStringLiteral("faces"));
        }
        // And a popup or dialog that no key opens (the iCloud menu, Sign Out), by objectName, with
        // what it is about, a JSON object of its properties.
        if (const QString popup = qEnvironmentVariable("CHITRA_LOOK_OPEN"); !popup.isEmpty()) {
            QTimer::singleShot(800, &app, [&engine, popup] {
                QObject *object = engine.rootObjects().constFirst()->findChild<QObject *>(popup);
                if (!object)
                    return;
                const QVariantMap about = QJsonDocument::fromJson(qgetenv("CHITRA_LOOK_OPEN_WITH")).object().toVariantMap();
                for (auto it = about.cbegin(); it != about.cend(); ++it)
                    object->setProperty(it.key().toUtf8().constData(), it.value());
                QMetaObject::invokeMethod(object, "open");
            });
        }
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
                        return;
                    }
                }
                // Nobody's shortcut: a key for what has the focus, such as a sheet's search field.
                const int code = key[0].key();
                const QString text = code < 0x80 ? QString(QChar(code)).toLower() : QString();
                for (const auto type : {QEvent::KeyPress, QEvent::KeyRelease}) {
                    QKeyEvent event(type, code, key[0].keyboardModifiers(), text);
                    QCoreApplication::sendEvent(engine.rootObjects().constFirst(), &event);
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
