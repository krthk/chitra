#include "handout.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <unistd.h>

#include "dragout.h"

namespace chitra::handout {

namespace {
const QString kPrefix = QStringLiteral("chitra-open-");
} // namespace

QString defaultRoot() {
    return qEnvironmentVariable("TMPDIR", QStringLiteral("/var/tmp"));
}

QString create(const QString &root, const QString &src, const QString &fileName, QString *error) {
    // mkdtemp: a new directory only this user can enter, whatever else is in a shared root.
    QTemporaryDir dir(QDir(root).filePath(kPrefix + QStringLiteral("XXXXXX")));
    if (!dir.isValid()) {
        if (error)
            *error = dir.errorString();
        return {};
    }
    const QString copy = dir.filePath(dragout::nameMatchingContent(fileName, src));
    if (!dragout::placeFile(src, copy, error))
        return {};
    QFile::setPermissions(copy, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    dir.setAutoRemove(false);
    return copy;
}

void remove(const QString &copy) {
    const QDir dir = QFileInfo(copy).absoluteDir();
    if (dir.dirName().startsWith(kPrefix))
        QDir(dir).removeRecursively();
}

int prune(const QString &root, qint64 maxAgeSecs) {
    const QDateTime cutoff = QDateTime::currentDateTime().addSecs(-maxAgeSecs);
    int removed = 0;
    const QFileInfoList dirs = QDir(root).entryInfoList({kPrefix + QLatin1Char('*')}, QDir::Dirs | QDir::NoSymLinks);
    for (const QFileInfo &info : dirs) {
        // The root is shared: another user's directory could be swapped for a link meanwhile.
        if (info.ownerId() != ::getuid())
            continue;
        QDir dir(info.absoluteFilePath());
        QDateTime touched = info.lastModified();
        const QFileInfoList files = dir.entryInfoList(QDir::Files | QDir::Hidden);
        for (const QFileInfo &file : files)
            touched = std::max(touched, file.lastModified());
        if (touched < cutoff && dir.removeRecursively())
            ++removed;
    }
    return removed;
}

} // namespace chitra::handout
