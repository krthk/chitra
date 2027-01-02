#pragma once

#include <QDate>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <functional>

class QThreadPool;

namespace chitra {

struct BackendOptions {
    QString dataDir;
    QString cacheDir;
    QString sessionDir;
    QString syncExecutable;
    bool autoStartICloud = true;
    // The user's settings (config.toml, F0.4). Empty: defaults and environment only.
    QString configPath;
    // Today's date; tests set it to move Recently Added's window. Empty: the system clock.
    std::function<QDate()> today;
    // The sample library `chitra --demo` opens (demo::findSampleLibrary); empty if missing.
    QString sampleLibrary;
    // This process is the demo: dataDir and cacheDir are its temporary folder.
    bool demo = false;
    bool openSignIn = false;
    // What this window was started with (--sign-in, files), for Retry to start the next one alike.
    QStringList arguments;
    // This program, to run `chitra index`; empty: it can't be (tests).
    QStringList program;
    // Lets search.index = "auto" and "local" run it without being asked. Off for tests, unless
    // they are about that; the real app has it on.
    bool autoIndex = false;
    // The model that checks photos (search.check, ReaderJob): whether the worker may be asked about it, and may download
    // it. Never for tests, unless they are about that.
    enum class Reader { Never, Ask, Get };
    Reader reader = Reader::Never;
    // Names the towns of photos after the catalog loads and after each sync (#744). Off for tests, which start a
    // pass themselves (townNames()) when they are about that; the real app has it on.
    bool nameTowns = false;
    // Called as this quits with photos left for the index: indexafterclose::start(). Empty: never,
    // and none is looked for at the start (tests).
    std::function<void()> startIndexAfterClose;
    QString powerSupplies = QStringLiteral("/sys/class/power_supply");
    qint64 indexDownloadsAgainMs = 3'600'000; // AutoIndex::Host::downloadsAgainMs
    qint64 indexPowerSeenMs = 30'000;         // AutoIndex::Host::powerSeenMs
    // The desktop portal's bus name, asked to hold off idle during a slideshow and to
    // choose an app for Open with. Empty: never asked (tests, unless they give a fake
    // portal's name).
    QString portalService;
    // Where the copies for Open with go (handout::defaultRoot).
    QString handoutDir;
    // Opens a file in the user's app for it; tests record the URL. Empty:
    // QDesktopServices::openUrl.
    std::function<bool(const QUrl &)> openUrl;
    // Tests: see CatalogLoader::setAfterFirstPart.
    std::function<void()> afterLoaderFirstPart;
    // Tests: called on the thread that checks which viewport thumbnails are cached.
    std::function<void()> onViewportThumbLookup;
    // Tests: called with m_ioPool when the backend starts, to keep its workers busy.
    std::function<void(QThreadPool *)> onIoPool;
};

// The real data, cache and session folders, config.toml, the installed sidecar and sample library.
BackendOptions defaultBackendOptions();

// Replaces destPath only once every byte is written.
void copyBytesAtomically(const QString &srcPath, const QString &destPath, QString *errorOut);

} // namespace chitra
