#pragma once

// Demo mode (#178): `chitra --demo` opens a sample library of CC0 photos without an
// Apple Account. It runs as its own process, keeps everything it writes in a temporary
// folder that goes when it quits, starts no sidecar and offers no iCloud writes.

#include <QProcessEnvironment>
#include <QString>

#include <memory>

class QTemporaryDir;

namespace chitra::demo {

// The sample library tools/demo/build_demo.py made: next to a built binary, under an
// install prefix, or in the system data folders. Empty when it isn't there.
QString findSampleLibrary(const QString &appDir);

// Copies the sample catalog into dataDir and its media into cacheDir/demo.
bool installSampleLibrary(const QString &sampleDir, const QString &dataDir, const QString &cacheDir,
                          QString *error);

// One demo process's temporary home. Starting it points XDG_CACHE_HOME into the folder,
// so Qt's own caches (the QML disk cache under ~/.cache/chitra among them) stay out of
// the real ones too; the catalog and settings go to dataDir(), which Backend is given.
// Destroying it puts the environment back and removes the folder.
class Session {
public:
    Session();
    ~Session();
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    bool start(const QString &sampleDir, QString *error);
    QString root() const;
    QString dataDir() const;
    QString cacheDir() const;
    // The environment this process had before start(): what normal Chitra is relaunched with.
    QProcessEnvironment normalEnvironment() const { return m_normalEnvironment; }

private:
    std::unique_ptr<QTemporaryDir> m_dir;
    QProcessEnvironment m_normalEnvironment;
    QByteArray m_savedCacheHome;
    bool m_hadCacheHome = false;
    bool m_started = false;
};

} // namespace chitra::demo
