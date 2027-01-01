// UI tests: the shared harness's members that need the backend's image providers.
#include "ui_test_support.h"

#include "maptileprovider.h"
#include "peoplecontroller.h"
#include "photocorners.h"
#include "recordprobe.h"
#include "thumbimageprovider.h"

namespace chitra_test {

UiHarness::~UiHarness() {
    QObject::disconnect(noticeWatch);
    chitra::rec::finish(); // as main() does: before the window and Backend go
    if (backend) {
        backend->detachImageProvider();
        backend->detachMapTileProvider();
    }
    if (translator)
        QCoreApplication::removeTranslator(translator.get());
    QLocale::setDefault(oldLocale);
    QGuiApplication::setLayoutDirection(oldDirection);
}

bool UiHarness::init(const QString &prefix,
                     const QString &language,
                     bool light,
                     const std::function<bool(const QString &dataDir, const QString &rootDir)> &seedDb,
                     const QString &syncExecutable,
                     bool autoStartICloud) {
    artifactPrefix = prefix;
    if (!dir.isValid())
        return false;
    if (!QDir(dir.path()).mkpath("theme") || !QDir(dir.path()).mkpath("data"))
        return false;
    if (!writeFile(dir.filePath("language"), language.toUtf8()))
        return false;
    if (light) {
        if (!writeFile(dir.filePath("theme/colors.toml"),
                       "mode = \"light\"\nbackground = \"#eff1f5\"\nforeground = \"#4c4f69\"\naccent = \"#1e66f5\"\n"))
            return false;
    }
    if (seedDb && !seedDb(dir.filePath("data"), dir.path()))
        return false;

    translator = std::make_unique<Translator>(dir.filePath("language"));
    QCoreApplication::installTranslator(translator.get());
    QString hyprctl;
    if (hyprlandTouchpadScrollFactor > 0 || !desktopAnimations) {
        hyprctl = dir.filePath("hyprctl");
        const qreal factor = hyprlandTouchpadScrollFactor > 0 ? hyprlandTouchpadScrollFactor : 1;
        if (!writeFile(hyprctl, "#!/bin/sh\necho '{\"option\": \"input:touchpad:scroll_factor\", \"float\": "
                                    + QByteArray::number(factor, 'f', 6) + ", \"set\": true }'\necho\n"
                                    + "echo '{\"option\": \"animations:enabled\", \"bool\": "
                                    + (desktopAnimations ? "true" : "false") + " }'\n")
            || !QFile::setPermissions(hyprctl, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner))
            return false;
    }
    theme = std::make_unique<Theme>(dir.path(), nullptr, hyprctl);
    if (!hyprctl.isEmpty()
        && !QTest::qWaitFor([&] {
               return (hyprlandTouchpadScrollFactor <= 0 || theme->touchpadScrollFactor() == hyprlandTouchpadScrollFactor)
                   && theme->animations() == desktopAnimations;
           }, 5000))
        return false;

    chitra::Backend::Options options;
    options.dataDir = dir.filePath("data");
    options.onIoPool = [this](QThreadPool *pool) { ioPool = pool; };
    options.cacheDir = dir.filePath("cache");
    options.sessionDir = dir.filePath("session");
    // A stand-in speaks the protocol on stdin and stdout; one named chitra-sync knows `start` itself.
    options.syncExecutable = QFileInfo::exists(syncExecutable) && QFileInfo(syncExecutable).fileName() != "chitra-sync"
            && !syncExecutable.endsWith(".standin") // fakeSidecar() has done it
        ? standIn(syncExecutable) : syncExecutable;
    options.autoStartICloud = autoStartICloud;
    options.configPath = dir.filePath("config/chitra/config.toml");
    if (!icloudWrites)
        configText += "\n[icloud]\nwrites = false\n";
    if (!configText.isEmpty()) {
        QDir().mkpath(QFileInfo(options.configPath).absolutePath());
        QFile config(options.configPath);
        if (!config.open(QIODevice::WriteOnly) || config.write(configText) < 0)
            return false;
    }
    options.sampleLibrary = chitra::demo::findSampleLibrary(QCoreApplication::applicationDirPath());
    options.handoutDir = dir.filePath("handout");
    if (!QDir().mkpath(options.handoutDir))
        return false;
    options.program = SearchWorker::program(options.dataDir);
    options.demo = demo;
    options.openSignIn = openSignIn;
    options.autoIndex = autoIndex;
    options.reader = reader;
    options.powerSupplies = dir.filePath("power");
    options.openUrl = [this](const QUrl &url) {
        openedUrls << url;
        if (whileOpening)
            whileOpening();
        return openerWorks;
    };
    backend = std::make_unique<chitra::Backend>(options, &picker);
    // noticeChanged also tells of errors, which leave the notice as it was: only a new text counts.
    noticeWatch = QObject::connect(backend.get(), &chitra::Backend::noticeChanged, backend.get(), [this, shown = QString()]() mutable {
        if (const QString now = backend->noticeMessage(); now != std::exchange(shown, now) && !now.isEmpty())
            notices << now;
    });
    // As main() does: CHITRA_RECORD=1 records the test's window into CHITRA_RECORD_DIR. Only into a
    // directory the test gave: a CHITRA_RECORD=1 left in the shell must not reach the user's own recording.
    if (!qEnvironmentVariableIsEmpty("CHITRA_RECORD_DIR"))
        chitra::rec::startIfWanted(*backend);
    modelTester = std::make_unique<QAbstractItemModelTester>(
        backend->rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);

    QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&](const QList<QQmlError> &errors) {
        for (const auto &error : errors) {
            // The fixtures' face pictures that are gone from the cache (seedPeopleCatalog, SearchWorker::faces):
            // the app shows an initial for them, wherever faces are drawn.
            if (!error.toString().contains(QLatin1String("image://face/crop-lost")))
                warnings << error.toString();
        }
    });
    engine.addImageProvider("chitra", backend->createImageProvider());
    engine.addImageProvider("corners", new PhotoCornersProvider);
    engine.addImageProvider("maptile", backend->createMapTileProvider());
    engine.addImageProvider("face", backend->createFaceImageProvider());
    // As in main.cpp.
    QObject::connect(translator.get(), &Translator::changed, &engine, &QQmlEngine::retranslate);
    QObject::connect(translator.get(), &Translator::changed, backend.get(), &chitra::Backend::reformatDates);
    engine.rootContext()->setContextProperty("backend", backend.get());
    engine.rootContext()->setContextProperty("translator", translator.get());
    engine.rootContext()->setContextProperty("theme", theme.get());
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return false;
    chitra::rec::install(engine, *backend);
    window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
    if (!window)
        return false;
    window->setProperty("shelfSlideMs", 0); // positions are read right after the search shelf opens or closes
    if (!QTest::qWaitForWindowExposed(window))
        return false;
    window->requestActivate();
    (void)QTest::qWaitForWindowActive(window, 3000);
    root = window->contentItem();
    initialized = (root != nullptr);
    return initialized;
}

} // namespace chitra_test
