// `chitra export` and `chitra show` (#18). Neither talks to iCloud: a file that isn't cached
// is downloaded by the running app or, without one, by a chitra-sync of the command's own
// (clifetch.h).

#include "clicatalog.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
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

#include "backend.h"
#include "catalogquery.h"
#include "clifetch.h"
#include "dragout.h"
#include "singleinstance.h"

namespace cli {

namespace {

using chitra::CacheTier;
using chitra::SingleInstance;
using chitra::query::CachedFile;

// Few at a time: stopping the command leaves little behind for the app to finish.
constexpr int kDownloadsAtOnce = 8;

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
        chitra::Backend::copyBytesAtomically(file.path, target, &copyError);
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
    const Downloads end = downloadFiles(wanted, tier, timeoutSec, [&](const CachedFile &asked, QString error) {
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
    }, -1, [&fetcher](const CachedFile &file, CacheTier size, QObject *owner, const Fetcher::Answer &ended) {
        fetcher.download(file, size, owner, ended);
    });
    if (end != Downloads::Ended)
        fetcher.forget();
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
    const QString time = file.captureEpochMs > 0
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

static void askApp(const CachedFile &file, const QString &tierName, QObject *owner,
                   const std::function<void(const QString &)> &ended) {
    auto *watcher = new QDBusPendingCallWatcher(SingleInstance::requestDownload(file.source, file.id, tierName), owner);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, watcher, [watcher, ended] {
        watcher->deleteLater();
        const QDBusPendingReply<QString> reply = *watcher;
        ended(reply.isError() ? QStringLiteral("Chitra didn't answer: %1").arg(reply.error().message()) : reply.value());
    });
}

void appDownload(const CachedFile &file, CacheTier tier, QObject *owner,
                 const std::function<void(const QString &)> &ended) {
    askApp(file, chitra::cacheTierName(tier), owner, ended);
}

void appDownloadForIndex(const CachedFile &file, CacheTier tier, QObject *owner,
                         const std::function<void(const QString &)> &ended) {
    askApp(file, tier == CacheTier::Display ? QString(chitra::kIndexTier) : chitra::cacheTierName(tier), owner, ended);
}

void requestLink(const CachedFile &file, QObject *owner, const std::function<void(const QJsonObject &)> &answer) {
    auto *watcher = new QDBusPendingCallWatcher(SingleInstance::requestLink(file.source, file.id), owner); // has a timeout
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, watcher, [watcher, answer] {
        watcher->deleteLater();
        const QDBusPendingReply<QString> reply = *watcher;
        if (reply.isError()) {
            return answer({{QStringLiteral("error"), QStringLiteral("Chitra didn't answer: %1").arg(reply.error().message())},
                           {QStringLiteral("silent"), true}});
        }
        answer(QJsonDocument::fromJson(reply.value().toUtf8()).object());
    });
}

Downloads downloadFiles(const QVector<CachedFile> &wanted, CacheTier tier, int timeoutSec,
                        const std::function<bool(const CachedFile &, const QString &error)> &ended, int stopFd,
                        const Download &download) {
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
    QObject calls; // owns what waits for an answer: a stalled app can take days to give one
    std::function<void()> startNext = [&] {
        if (next >= wanted.size())
            return;
        const CachedFile &file = wanted.at(next++);
        download(file, tier, &calls, [&](const QString &error) {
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
    for (int i = 0; i < kDownloadsAtOnce; ++i)
        startNext();
    loop.exec();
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
    QCommandLineParser parser;
    for (const char *name : {"json", "help", "force"})
        parser.addOption(QCommandLineOption(QLatin1String(name)));
    for (const char *name : {"to", "size", "timeout"})
        parser.addOption(QCommandLineOption(QLatin1String(name), QString(), QStringLiteral("value")));
    QStringList rest = args;
    rest.removeAt(1);
    if (!parser.parse(rest))
        return usageError(command, parser.errorText());
    if (parser.isSet(QStringLiteral("help"))) {
        out(QStringLiteral(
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
            "What isn't cached is downloaded with the iCloud sign-in saved in Chitra: by the app if it\n"
            "is running, else by this command, without a window. Exit code 3 means some or all photos\n"
            "weren't exported."));
        return 0;
    }

    QStringList ids;
    if (!photoIds(parser.positionalArguments(), &ids))
        return runtimeError(QStringLiteral("could not read standard input"));
    if (parser.positionalArguments().isEmpty())
        return usageError(command, QStringLiteral("give at least one photo id, or - to read them from standard input"));
    if (parser.value(QStringLiteral("to")).isEmpty())
        return usageError(command, QStringLiteral("--to needs a folder"));
    QVector<CacheTier> tiers{CacheTier::Display, CacheTier::Thumb, CacheTier::Preview};
    if (parser.isSet(QStringLiteral("size"))) {
        const std::optional<CacheTier> size = sizeTier(parser.value(QStringLiteral("size")));
        if (!size)
            return usageError(command, QStringLiteral("--size is thumb, preview, medium or original"));
        tiers = {*size};
    }
    int timeoutSec = kDefaultTimeoutSec;
    if (parser.isSet(QStringLiteral("timeout"))) {
        bool ok = false;
        timeoutSec = parser.value(QStringLiteral("timeout")).toInt(&ok);
        if (!ok || timeoutSec < 1 || timeoutSec > 86400)
            return usageError(command, QStringLiteral("--timeout is from 1 to 86400 seconds"));
    }

    const chitra::Backend::Options paths = chitra::Backend::defaultOptions();
    chitra::query::Catalog catalog(paths.dataDir, paths.cacheDir);
    QString error;
    if (!catalog.open(&error))
        return runtimeError(error);
    const QDir dir(QFileInfo(parser.value(QStringLiteral("to"))).absoluteFilePath());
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

    Exporter exporter(dir, parser.isSet(QStringLiteral("force")));
    QJsonArray notFound;
    Fetcher fetcher(paths);
    if (!fetchFiles(fetcher, catalog, ids, tiers, timeoutSec, [&](const CachedFile &file) { exporter.add(file); },
                    [&](const QString &id, const QString &reason) { exporter.miss(id, reason); }, &notFound, &error))
        return runtimeError(error);

    if (parser.isSet(QStringLiteral("json"))) {
        const QJsonObject result{{QStringLiteral("to"), dir.path()},
                                 {QStringLiteral("exported"), exporter.exported},
                                 {QStringLiteral("missing"), exporter.missing},
                                 {QStringLiteral("not_found"), notFound}};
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
    }
    return exporter.missing.isEmpty() && notFound.isEmpty() ? 0 : 3;
}

int runShow(const QStringList &args) {
    const QString command = QStringLiteral("show");
    QCommandLineParser parser;
    parser.addOption(QCommandLineOption(QStringLiteral("help")));
    QStringList rest = args;
    rest.removeAt(1);
    if (!parser.parse(rest))
        return usageError(command, parser.errorText());
    if (parser.isSet(QStringLiteral("help"))) {
        out(QStringLiteral("Usage: chitra show <id>\n\nOpens the photo in the Chitra window, starting Chitra if needed."));
        return 0;
    }
    if (parser.positionalArguments().size() != 1)
        return usageError(command, QStringLiteral("give one photo id"));
    const QString id = parser.positionalArguments().constFirst();

    const chitra::Backend::Options paths = chitra::Backend::defaultOptions();
    chitra::query::Catalog catalog(paths.dataDir, paths.cacheDir);
    QString error;
    if (!catalog.open(&error))
        return runtimeError(error);
    const CachedFile photo = catalog.find(id, {}, &error);
    if (!error.isEmpty())
        return runtimeError(error);
    if (photo.source.isEmpty())
        return runtimeError(QStringLiteral("no photo with id %1").arg(id));

    const QString uri = chitra::showUri(photo.source + QLatin1Char('|') + id);
    if (SingleInstance::isRunning()) {
        if (SingleInstance::forward({uri}, qEnvironmentVariable("XDG_ACTIVATION_TOKEN")))
            return 0;
        return runtimeError(QStringLiteral("Chitra is running but didn't answer"));
    }
    if (!startApp({uri}))
        return runtimeError(QStringLiteral("could not start %1").arg(QCoreApplication::applicationFilePath()));
    return 0;
}

} // namespace cli
