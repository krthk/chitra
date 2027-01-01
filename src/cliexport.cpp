// `chitra export`, `chitra show` (#18) and `chitra import` (#238). None talks to iCloud: a file that isn't cached
// is downloaded by the library's chitra-sync (clifetch.h).

#include "clicatalog.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QSet>
#include <QSocketNotifier>
#include <QTimeZone>
#include <QTimer>

#include <cstdio>
#include <functional>
#include <optional>

#include "backendoptions.h"
#include "catalogquery.h"
#include "clifetch.h"
#include "clisync.h"
#include "dragout.h"
#include "singleinstance.h"

namespace cli {

namespace {

using chitra::CacheTier;
using chitra::SingleInstance;
using chitra::query::CachedFile;

// Asked for ahead: the 4 that chitra-sync downloads at once (EXPORT_DOWNLOADS), and enough waiting
// ones to fill a lookup of 25. No more: hidden or deleted meanwhile, the rest are never asked for.
constexpr int kDownloadsAskedFor = 28;

struct Size {
    const char *name;
    CacheTier tier;
};
constexpr Size kSizes[] = {
    {"thumb", CacheTier::Thumb},
    {"preview", CacheTier::Preview},
    {"medium", CacheTier::Display},
    {"original", CacheTier::Original},
};

class Exporter {
public:
    Exporter(const QDir &dir, bool force) : m_dir(dir), m_force(force) {}

    void add(const CachedFile &file) {
        QString error;
        const QString path = copy(file, &error);
        if (path.isEmpty()) {
            miss(file.id, error);
            return;
        }
        exported << QJsonObject{{QStringLiteral("id"), file.id},
                                {QStringLiteral("file"), path},
                                {QStringLiteral("size"), sizeName(file.tier)},
                                {QStringLiteral("bytes"), QFileInfo(path).size()}};
    }

    void miss(const QString &id, const QString &reason) {
        missing << QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("reason"), reason}};
    }

    QJsonArray exported;
    QJsonArray missing;

private:
    // Returns the path written, or an empty string and the error.
    QString copy(const CachedFile &file, QString *error) {
        const QFileInfo name(exportName(file));
        QString path;
        bool replacing = false, link = false;
        for (int n = 1;; ++n) {
            path = m_dir.filePath(n == 1 ? name.fileName()
                                         : QStringLiteral("%1_%2.%3").arg(name.completeBaseName(), QString::number(n), name.suffix()));
            const QFileInfo existing(path);
            const bool taken = existing.exists() || existing.isSymLink();
            if (taken && (!m_force || m_written.contains(path) || existing.isDir()))
                continue;
            replacing = taken;
            link = existing.isSymLink();
            if (replacing)
                break;
            // Creating the file claims its name, also from another export into this folder.
            QFile claim(path);
            if (claim.open(QIODevice::WriteOnly | QIODevice::NewOnly))
                break;
            if (!QFileInfo::exists(path)) {
                *error = QStringLiteral("could not write %1: %2").arg(path, claim.errorString());
                return {};
            }
            --n; // someone else just took it: look at it again
        }
        // A link would be written through, to wherever it points: write beside it, then take its name.
        const QString target = link ? m_dir.filePath(QStringLiteral(".chitra-export-%1").arg(QCoreApplication::applicationPid()))
                                    : path;
        QString copyError;
        chitra::copyBytesAtomically(file.path, target, &copyError);
        if (link && copyError.isEmpty()
            && std::rename(QFile::encodeName(target).constData(), QFile::encodeName(path).constData()) != 0) {
            copyError = qt_error_string();
            QFile::remove(target);
        }
        if (!copyError.isEmpty()) {
            if (!replacing)
                QFile::remove(path); // the empty file that claimed the name
            *error = QStringLiteral("could not write %1: %2").arg(path, copyError);
            return {};
        }
        m_written.insert(path);
        return path;
    }

    QDir m_dir;
    bool m_force;
    QSet<QString> m_written;
};

// Hands each file over as it arrives, before the cache limit can remove it.
void download(Fetcher &fetcher, chitra::query::Catalog &catalog, const QVector<CachedFile> &wanted, CacheTier tier,
              int timeoutSec,
              const std::function<void(const CachedFile &)> &found,
              const std::function<void(const QString &, const QString &)> &missing) {
    note(QStringLiteral("downloading %1 of size %2").arg(wanted.size()).arg(sizeName(tier)));
    QSet<QString> waiting;
    for (const CachedFile &file : wanted)
        waiting.insert(file.id);
    downloadFiles(fetcher, wanted, tier, timeoutSec, [&](const CachedFile &asked, QString error) {
        if (error.isEmpty()) {
            const CachedFile file = catalog.find(asked.id, {tier}, &error);
            if (!file.path.isEmpty())
                found(file);
            else if (error.isEmpty())
                error = QStringLiteral("no longer in the cache");
        }
        if (!error.isEmpty())
            missing(asked.id, error);
        waiting.remove(asked.id);
        note(QStringLiteral("%1 of %2%3").arg(wanted.size() - waiting.size()).arg(wanted.size())
                 .arg(error.isEmpty() ? QString() : QStringLiteral(" (failed: %1)").arg(error)));
        return true;
    });
    for (const CachedFile &file : wanted) {
        if (waiting.contains(file.id))
            missing(file.id, QStringLiteral("timed out waiting for the download"));
    }
}

} // namespace

QString sizeName(CacheTier tier) {
    for (const Size &size : kSizes) {
        if (size.tier == tier)
            return QLatin1String(size.name);
    }
    return {};
}

std::optional<CacheTier> sizeTier(const QString &name) {
    for (const Size &size : kSizes) {
        if (name == QLatin1String(size.name))
            return size.tier;
    }
    return std::nullopt;
}

// "20240310-050000_IMG_0001.jpg": the time is the photo's own, so names sort by it. The
// extension is the cached file's, as a HEIC's medium size is a JPEG.
QString exportName(const CachedFile &file) {
    QString name = chitra::sanitizeExportFilename(file.filename, file.id);
    if (!file.path.isEmpty()) {
        const QString suffix = QFileInfo(file.path).suffix();
        if (QFileInfo(name).suffix().compare(suffix, Qt::CaseInsensitive) != 0)
            name = QFileInfo(name).completeBaseName() + QLatin1Char('.') + suffix;
        name = chitra::dragout::nameMatchingContent(name, file.path); // iCloud can serve a HEIC for that JPEG
    }
    const QString time = file.captureEpochMs != 0
        ? QDateTime::fromMSecsSinceEpoch(file.captureEpochMs, QTimeZone::fromSecondsAheadOfUtc(file.tzOffsetSec))
              .toString(QStringLiteral("yyyyMMdd-HHmmss"))
        : QStringLiteral("undated");
    // Again, for the length.
    return chitra::sanitizeExportFilename(time + QLatin1Char('_') + name, file.id);
}

bool fetchFiles(Fetcher &fetcher, chitra::query::Catalog &catalog, const QStringList &ids,
                const QVector<CacheTier> &tiers, int timeoutSec, const std::function<void(const CachedFile &)> &found,
                const std::function<void(const QString &, const QString &)> &missing, QJsonArray *notFound,
                QString *error) {
    QVector<CachedFile> uncached;
    for (const QString &id : ids) {
        const CachedFile file = catalog.find(id, tiers, error);
        if (!error->isEmpty())
            return false;
        if (file.source.isEmpty())
            *notFound << id;
        else if (file.path.isEmpty())
            uncached << file;
        else
            found(file);
    }

    const CacheTier tier = tiers.first();
    if (tier == CacheTier::Original) {
        uncached.removeIf([&](const CachedFile &file) {
            if (!file.hasOriginal)
                missing(file.id, QStringLiteral("iCloud lists no original for it; try --size medium"));
            return !file.hasOriginal;
        });
    }
    if (uncached.isEmpty())
        return true;
    if (tier != CacheTier::Preview) {
        download(fetcher, catalog, uncached, tier, timeoutSec, found, missing);
        return true;
    }
    // The app makes these from thumbnails; iCloud has none.
    for (const CachedFile &file : std::as_const(uncached))
        missing(file.id, QStringLiteral("no preview made yet; try --size thumb"));
    return true;
}

Downloads downloadFiles(Fetcher &fetcher, const QVector<CachedFile> &wanted, CacheTier tier, int timeoutSec,
                        const std::function<bool(const CachedFile &, const QString &error)> &ended, int stopFd) {
    if (wanted.isEmpty())
        return Downloads::Ended;
    QEventLoop loop;
    Downloads result = Downloads::Ended;
    const auto quit = [&](Downloads why) {
        result = why;
        loop.quit();
    };
    QTimer quiet; // nothing has ended for this long
    quiet.setSingleShot(true);
    quiet.setInterval(timeoutSec * 1000);
    QObject::connect(&quiet, &QTimer::timeout, &loop, [&] { quit(Downloads::TimedOut); });
    std::optional<QSocketNotifier> stop;
    if (stopFd >= 0) {
        stop.emplace(stopFd, QSocketNotifier::Read);
        QObject::connect(&*stop, &QSocketNotifier::activated, &loop, [&] { quit(Downloads::Stopped); });
    }

    qsizetype next = 0, finished = 0;
    std::function<void()> startNext = [&] {
        if (next >= wanted.size())
            return;
        const CachedFile &file = wanted.at(next++);
        fetcher.download(file, tier, [&](const QString &error) {
            if (result != Downloads::Ended) // given up, in the same turn of the loop
                return;
            const bool goOn = ended(file, error);
            quiet.start();
            if (!goOn)
                quit(Downloads::Stopped);
            else if (++finished == wanted.size())
                loop.quit();
            else
                startNext();
        });
    };
    quiet.start();
    for (int i = 0; i < kDownloadsAskedFor; ++i)
        startNext();
    loop.exec();
    if (result != Downloads::Ended)
        fetcher.forget();
    return result;
}

bool photoIds(const QStringList &arguments, QStringList *ids) {
    for (const QString &argument : arguments) {
        if (argument != QLatin1String("-")) {
            *ids << argument;
            continue;
        }
        QFile input;
        if (!input.open(stdin, QIODevice::ReadOnly))
            return false;
        for (const QByteArray &line : input.readAll().split('\n')) {
            if (const QString id = QString::fromUtf8(line).trimmed(); !id.isEmpty())
                *ids << id;
        }
    }
    ids->removeDuplicates();
    return true;
}

bool startApp(const QStringList &args) {
    QProcess app;
    app.setProgram(QCoreApplication::applicationFilePath());
    app.setArguments(args);
    // Not this command's streams: a script reading them would wait until the window closes.
    app.setStandardInputFile(QProcess::nullDevice());
    app.setStandardOutputFile(QProcess::nullDevice());
    app.setStandardErrorFile(QProcess::nullDevice());
    return app.startDetached();
}

int runExport(const QStringList &args) {
    const QString command = QStringLiteral("export");
    CommandLine line(args, {"json", "force"}, {"to", "size", "timeout"});
    if (const auto ended = line.parse(QStringLiteral(
            "Usage: chitra export <id>... --to <dir> [--size thumb|preview|medium|original] [--force]\n"
            "                     [--timeout <seconds>] [--json]\n"
            "\n"
            "Copies photo files into <dir>, named by capture time. `-` reads ids from standard input,\n"
            "one per line. The files are yours to handle: whoever runs this gets them.\n"
            "\n"
            "  --size       Smallest first: preview (192 px), thumb (about 480 px), medium (screen size,\n"
            "               with edits) or original (as taken, without edits). Default: the best one\n"
            "               cached up to medium.\n"
            "               A video is a still picture in every size but original.\n"
            "  --force      Replace files of the same name instead of adding _2, _3...\n"
            "  --timeout    Give up when no download has finished for this long (default 300)\n"
            "\n"
            "What isn't cached is downloaded with the iCloud sign-in saved in Chitra, whether or not\n"
            "its window is open. Exit code 3 means some or all photos weren't exported.")))
        return *ended;

    QStringList ids;
    if (!photoIds(line.words(), &ids))
        return runtimeError(QStringLiteral("could not read standard input"));
    if (line.words().isEmpty())
        return usageError(command, QStringLiteral("give at least one photo id, or - to read them from standard input"));
    if (line.value("to").isEmpty())
        return usageError(command, QStringLiteral("--to needs a folder"));
    QVector<CacheTier> tiers{CacheTier::Display, CacheTier::Thumb, CacheTier::Preview};
    if (line.given("size")) {
        const std::optional<CacheTier> size = sizeTier(line.value("size"));
        if (!size)
            return usageError(command, QStringLiteral("--size is thumb, preview, medium or original"));
        tiers = {*size};
    }
    int timeoutSec = kDefaultTimeoutSec;
    if (!line.number("timeout", 1, 86400, &timeoutSec))
        return usageError(command, QStringLiteral("--timeout is from 1 to 86400 seconds"));

    const chitra::BackendOptions paths = chitra::defaultBackendOptions();
    chitra::query::Catalog catalog(paths.dataDir, paths.cacheDir);
    QString error;
    if (!catalog.open(&error, chitra::query::Catalog::Upgrade::WhenAlone))
        return runtimeError(error);
    const QDir dir(QFileInfo(line.value("to")).absoluteFilePath());
    QStringList created; // the folders that aren't there yet, innermost first
    for (QString path = dir.path(); !QFileInfo::exists(path); path = QFileInfo(path).path())
        created << path;
    if (!QDir().mkpath(dir.path()))
        return runtimeError(QStringLiteral("could not create %1").arg(dir.path()));
    // Nothing exported: take them away again. (rmdir leaves a folder with anything in it.)
    const auto removeEmpty = qScopeGuard([&created] {
        for (const QString &path : std::as_const(created))
            QDir().rmdir(path);
    });

    const QJsonObject fresh = freshness(paths, catalog);
    Exporter exporter(dir, line.given("force"));
    QJsonArray notFound;
    Fetcher fetcher(paths);
    if (!fetchFiles(fetcher, catalog, ids, tiers, timeoutSec, [&](const CachedFile &file) { exporter.add(file); },
                    [&](const QString &id, const QString &reason) { exporter.miss(id, reason); }, &notFound, &error))
        return runtimeError(error);

    if (line.given("json")) {
        const QJsonObject result{{QStringLiteral("to"), dir.path()},
                                 {QStringLiteral("exported"), exporter.exported},
                                 {QStringLiteral("missing"), exporter.missing},
                                 {QStringLiteral("not_found"), notFound},
                                 {QStringLiteral("catalog"), fresh}};
        out(QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact)));
    } else {
        for (const QJsonValue &value : std::as_const(exporter.exported)) {
            const QJsonObject item = value.toObject();
            out(clean(QStringList{item.value(QStringLiteral("id")).toString(), item.value(QStringLiteral("size")).toString(),
                                  item.value(QStringLiteral("file")).toString()}
                          .join(QStringLiteral("  "))));
        }
        for (const QJsonValue &value : std::as_const(exporter.missing)) {
            const QJsonObject item = value.toObject();
            note(QStringLiteral("missing %1: %2")
                     .arg(item.value(QStringLiteral("id")).toString(), item.value(QStringLiteral("reason")).toString()));
        }
        for (const QJsonValue &id : std::as_const(notFound))
            note(QStringLiteral("no photo with id %1").arg(id.toString()));
        noteAge(fresh);
    }
    return exporter.missing.isEmpty() && notFound.isEmpty() ? 0 : 3;
}

// Hands the URIs to the running app, or starts one with them. Returns the exit code.
static int openInApp(const QStringList &uris) {
    if (SingleInstance::isRunning())
        return SingleInstance::forward(uris, qEnvironmentVariable("XDG_ACTIVATION_TOKEN"))
            ? 0 : runtimeError(QStringLiteral("Chitra is running but didn't answer"));
    return startApp(uris) ? 0 : runtimeError(QStringLiteral("could not start %1").arg(QCoreApplication::applicationFilePath()));
}

int runShow(const QStringList &args) {
    const QString command = QStringLiteral("show");
    CommandLine line(args, {});
    if (const auto ended = line.parse(QStringLiteral("Usage: chitra show <id>\n\nOpens the photo in the Chitra window, starting Chitra if needed.")))
        return *ended;
    if (line.words().size() != 1)
        return usageError(command, QStringLiteral("give one photo id"));
    const QString id = line.words().constFirst();

    const chitra::BackendOptions paths = chitra::defaultBackendOptions();
    chitra::query::Catalog catalog(paths.dataDir, paths.cacheDir);
    QString error;
    if (!catalog.open(&error, chitra::query::Catalog::Upgrade::WhenAlone))
        return runtimeError(error);
    const CachedFile photo = catalog.find(id, {}, &error);
    if (!error.isEmpty())
        return runtimeError(error);
    if (photo.source.isEmpty())
        return runtimeError(QStringLiteral("no photo with id %1").arg(id));

    return openInApp({chitra::showUri(photo.source + QLatin1Char('|') + id)});
}

int runImport(const QStringList &args) {
    const QString command = QStringLiteral("import");
    CommandLine line(args, {}, {"album"});
    if (const auto ended = line.parse(QStringLiteral(
            "Usage: chitra import <file or folder>... [--album <title or id>]\n"
            "\n"
            "Adds photos and videos to iCloud through the Chitra window, starting Chitra if needed, as if\n"
            "you dropped them on it: you can press Undo there for 5 seconds, and a folder, more than 50\n"
            "files or a Shared Album asks first. Doesn't wait for the upload.")))
        return *ended;
    if (line.words().isEmpty())
        return usageError(command, QStringLiteral("give at least one file or folder"));
    QStringList paths;
    for (const QString &path : line.words()) {
        const QFileInfo file(path);
        if (!file.isReadable()) // none goes, so that the command can be run again once it is right
            return runtimeError(QStringLiteral("can't read %1").arg(path));
        paths << file.absoluteFilePath();
    }
    chitra::AlbumInfo album;
    if (line.given("album")) {
        const chitra::BackendOptions where = chitra::defaultBackendOptions();
        chitra::query::Catalog catalog(where.dataDir, where.cacheDir);
        QString error;
        if (!catalog.open(&error, chitra::query::Catalog::Upgrade::WhenAlone) || !catalog.findAlbum(line.value("album"), &album, &error))
            return runtimeError(error);
    }
    return openInApp(chitra::importUris(paths, album.albumId));
}

} // namespace cli
