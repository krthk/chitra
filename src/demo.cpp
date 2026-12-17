#include "demo.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QTemporaryDir>

namespace chitra::demo {

static bool isCompleteSampleLibrary(const QString &dir) {
    const QDir root(dir);
    if (!QFileInfo(root.filePath(QStringLiteral("catalog.db"))).isFile())
        return false;
    const QDir media(root.filePath(QStringLiteral("media")));
    return media.exists() && !media.entryList(QDir::Files).isEmpty();
}

QString findSampleLibrary(const QString &appDir) {
    QStringList candidates = {
        QDir(appDir).filePath(QStringLiteral("demo")),                   // build/
        QDir(appDir).filePath(QStringLiteral("../share/chitra/demo")),   // an install prefix
    };
    candidates += QStandardPaths::locateAll(QStandardPaths::GenericDataLocation,
                                            QStringLiteral("chitra/demo"),
                                            QStandardPaths::LocateDirectory);
    for (const QString &dir : std::as_const(candidates)) {
        if (isCompleteSampleLibrary(dir))
            return QDir(dir).canonicalPath();
    }
    return {};
}

bool installSampleLibrary(const QString &sampleDir, const QString &dataDir, const QString &cacheDir,
                          QString *error) {
    const auto fail = [error](const QString &message) {
        if (error)
            *error = message;
        return false;
    };
    const QString media = QDir(cacheDir).filePath(QStringLiteral("demo"));
    if (!QDir().mkpath(dataDir) || !QDir().mkpath(media))
        return fail(QStringLiteral("Could not create %1").arg(QDir(cacheDir).path()));
    const QString catalog = QDir(dataDir).filePath(QStringLiteral("catalog.db"));
    if (!QFile::copy(QDir(sampleDir).filePath(QStringLiteral("catalog.db")), catalog))
        return fail(QStringLiteral("Could not copy the sample catalog from %1").arg(sampleDir));
    // An installed copy is read-only; the catalog must not be.
    QFile::setPermissions(catalog, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    const QDir sourceMedia(QDir(sampleDir).filePath(QStringLiteral("media")));
    if (!sourceMedia.exists())
        return fail(QStringLiteral("Sample media folder is missing in %1").arg(sampleDir));
    int copiedMedia = 0;
    QDirIterator it(sourceMedia.path(), QDir::Files);
    while (it.hasNext()) {
        const QString file = it.next();
        if (!QFile::copy(file, QDir(media).filePath(it.fileName())))
            return fail(QStringLiteral("Could not copy %1").arg(file));
        ++copiedMedia;
    }
    if (copiedMedia == 0)
        return fail(QStringLiteral("Sample media folder is empty in %1").arg(sampleDir));
    return true;
}

Session::Session() = default;

Session::~Session() {
    if (m_started) {
        if (m_hadCacheHome)
            qputenv("XDG_CACHE_HOME", m_savedCacheHome);
        else
            qunsetenv("XDG_CACHE_HOME");
    }
}

bool Session::start(const QString &sampleDir, QString *error) {
    if (sampleDir.isEmpty()) {
        if (error)
            *error = QStringLiteral("The sample library is not installed.");
        return false;
    }
    m_dir = std::make_unique<QTemporaryDir>(QDir(QDir::tempPath()).filePath(QStringLiteral("chitra-demo-XXXXXX")));
    if (!m_dir->isValid()) {
        if (error)
            *error = QStringLiteral("Could not create a temporary folder: %1").arg(m_dir->errorString());
        return false;
    }
    m_normalEnvironment = QProcessEnvironment::systemEnvironment();
    m_hadCacheHome = qEnvironmentVariableIsSet("XDG_CACHE_HOME");
    m_savedCacheHome = qgetenv("XDG_CACHE_HOME");
    qputenv("XDG_CACHE_HOME", QFile::encodeName(m_dir->filePath(QStringLiteral("cache"))));
    m_started = true;
    if (!installSampleLibrary(sampleDir, dataDir(), cacheDir(), error)) {
        if (m_hadCacheHome)
            qputenv("XDG_CACHE_HOME", m_savedCacheHome);
        else
            qunsetenv("XDG_CACHE_HOME");
        m_started = false;
        m_dir.reset();
        return false;
    }
    return true;
}

QString Session::root() const { return m_dir ? m_dir->path() : QString(); }
QString Session::dataDir() const { return m_dir ? m_dir->filePath(QStringLiteral("data/chitra")) : QString(); }
QString Session::cacheDir() const { return m_dir ? m_dir->filePath(QStringLiteral("cache/chitra")) : QString(); }

} // namespace chitra::demo
