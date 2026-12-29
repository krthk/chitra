// `chitra index`, and what `chitra search --text` and `chitra info --ocr` ask the image index worker
// (#435, #445, #446). The rest of a search is read from the index itself (IndexReader).
// The work is done by share/index/chitra_index.py, one process per command (but see keepDescriptionHelper()); its contract is
// in docs/architecture.md, "Image index". (The search field asks it too: SearchController.) `--fetch` and
// `--fetch-thumbnails` have images large enough to read downloaded (clifetch.h).

#include "clicatalog.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QProcess>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <functional>

#include <fcntl.h>
#include <unistd.h>

#include "backendoptions.h"
#include "catalogdb.h"
#include "catalogdb.h"
#include "clifetch.h"
#include "descriptionhelper.h"
#include "indexworker.h"

namespace cli {

namespace {

using chitra::query::CachedFile;

constexpr int kCancelled = 130;
// What --fetch and --fetch-thumbnails ask for. A batch is downloaded, then read, before the next one:
// a running app makes room in a full cache every few seconds, and without one this command does,
// by removing the medium sizes opened longest ago and the thumbnails of the oldest photos. Batches
// this large fit in what that frees unless the user set a very small limit; a file gone before it is
// read is offered again by the next run.
struct Fetch {
    chitra::CacheTier tier;
    const char *flag;
    const char *size; // as in `chitra export --size` and for the worker
    int defaultLimit, maxLimit;
    qsizetype batch; // thumbnails are small, and starting the GPU for each batch takes seconds
    int progressStep; // downloads between two progress events: what is said follows what arrives
};
constexpr Fetch kFetches[] = {
    {chitra::CacheTier::Display, "fetch", "medium", chitra::indexworker::kFetchLimit, 5000, 50, 1},
    {chitra::CacheTier::Thumb, "fetch-thumbnails", "thumb", chitra::indexworker::kFetchThumbnailsLimit, 100000, 1000, 10},
};
constexpr int kFetchTimeoutSec = 300; // as for `chitra export`

constexpr const char *kNoRuntime = "; if its runtime was never installed or uv's cache was cleaned, `chitra index` installs it";

chitra::DescriptionHelper *keptHelper = nullptr;

// Finds the worker. False when it can't, with the reason.
bool findWorker(const QStringList &arguments, bool offline, chitra::indexworker::Command *found, QString *error) {
    using chitra::indexworker::Command;
    const chitra::BackendOptions paths = chitra::defaultBackendOptions();
    const Command command = *found = chitra::indexworker::command(arguments, paths.dataDir, paths.cacheDir, offline);
    if (command.problem == Command::Problem::NoScript) {
        *error = QStringLiteral("could not find chitra_index.py, which should be installed with Chitra; reinstall it");
        return false;
    }
    if (command.problem == Command::Problem::NoUv) {
        *error = QStringLiteral("the image index needs uv, which isn't installed or not on PATH. "
                                "On Arch: sudo pacman -S uv. Elsewhere: https://docs.astral.sh/uv/");
        return false;
    }
    return true;
}

// Starts the worker; its stderr is this command's. False when it can't, with the reason.
bool startWorker(QProcess &worker, const QStringList &arguments, QString *error, bool offline = false) {
    chitra::indexworker::Command command;
    if (!findWorker(arguments, offline, &command, error))
        return false;
    chitra::indexworker::prepare(worker, command);
    worker.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    worker.start();
    if (worker.waitForStarted())
        return true;
    *error = QStringLiteral("could not start %1: %2").arg(worker.program(), worker.errorString());
    return false;
}

QString errorText(const QJsonObject &error) {
    const QString code = error.value(QStringLiteral("code")).toString();
    const QString message = error.value(QStringLiteral("message")).toString();
    if (code == QLatin1String("index_missing") || code == QLatin1String("model_missing"))
        return QStringLiteral("there is no image index yet: run `chitra index` first");
    if (code == QLatin1String("ocr_missing"))
        return QStringLiteral("the text in your photos hasn't been read yet: run `chitra index` first");
    if (code == QLatin1String("faces_missing"))
        return QStringLiteral("the faces in your photos haven't been looked for yet: run `chitra index` first");
    if (code == QLatin1String("unknown_person"))
        return message + QStringLiteral(": `chitra people` lists the names");
    if (code == QLatin1String("face_crops_unread"))
        return message + QStringLiteral(": run `chitra index` first");
    if (code == QLatin1String("index_mismatch"))
        return QStringLiteral("the image index is from another version of Chitra: run `chitra index` to rebuild it");
    if (code == QLatin1String("not_indexed"))
        return message + QStringLiteral(": run `chitra index` to add new photos");
    return message;
}

// What to say when the worker ended without the JSON it owes; uv's own message is on stderr.
// offline: as for startWorker(); uv may have lacked what it isn't allowed to download then.
QString brokenText(const QProcess &worker, bool offline) {
    const QString text = worker.exitStatus() == QProcess::NormalExit
        ? QStringLiteral("the image index worker failed (exit code %1)").arg(worker.exitCode())
        : QStringLiteral("the image index worker was killed");
    return offline ? text + QLatin1String(kNoRuntime) : text;
}

QString number(const QJsonObject &event, const char *name) {
    return QLocale(QLocale::English).toString(event.value(QLatin1String(name)).toInteger());
}

QString megabytes(const QJsonObject &event, const char *name) {
    return QString::number(event.value(QLatin1String(name)).toInteger() / 1000000);
}

QString processor(const QJsonObject &event) {
    return event.value(QStringLiteral("provider")).toString() == QLatin1String("cpu") ? QStringLiteral("CPU")
                                                                                     : QStringLiteral("GPU");
}

QString timeLeft(const QJsonObject &progress) {
    const double rate = progress.value(QStringLiteral("rate")).toDouble();
    if (rate <= 0)
        return {};
    const qint64 seconds = qint64((progress.value(QStringLiteral("total")).toDouble()
                                   - progress.value(QStringLiteral("done")).toDouble()) / rate);
    if (seconds < 60)
        return QStringLiteral(", %1 s left").arg(seconds);
    const qint64 minutes = seconds / 60;
    return minutes < 60 ? QStringLiteral(", %1 min left").arg(minutes)
                        : QStringLiteral(", %1 h %2 min left").arg(minutes / 60).arg(minutes % 60);
}

// Build events as text. What repeats overwrites one line, and only on a terminal.
class Progress {
public:
    void show(const QJsonObject &e) {
        const QString kind = e.value(QStringLiteral("event")).toString();
        if (kind == QLatin1String("download")) {
            update(QStringLiteral("Downloading the model: %1 of %2 MB").arg(megabytes(e, "done_bytes"), megabytes(e, "total_bytes")));
        } else if (kind == QLatin1String("gpu_runtime_download")) {
            line(QStringLiteral("Installing the GPU runtime (about 2.4 GB, once)"));
        } else if (kind == QLatin1String("warning")) {
            line(e.value(QStringLiteral("message")).toString());
        } else if (kind == QLatin1String("start") && isFetch(e)) {
            line((isThumbnails(e) ? QStringLiteral("Asking Chitra to download thumbnails of %1 photos")
                                  : QStringLiteral("Asking Chitra to download larger images of %1 photos"))
                     .arg(number(e, "total")));
        } else if (kind == QLatin1String("progress") && isFetch(e)) {
            const qint64 failed = e.value(QStringLiteral("failed")).toInteger();
            update(QStringLiteral("%1 of %2 downloaded%3")
                       .arg(number(e, "done"), number(e, "total"),
                            failed > 0 ? QStringLiteral(", %1 failed").arg(number(e, "failed")) : QString()));
        } else if (kind == QLatin1String("fetch_done")) {
            showFetched(e);
        } else if (kind == QLatin1String("start")) {
            const QString stage = e.value(QStringLiteral("stage")).toString();
            line((stage == QLatin1String("text")    ? QStringLiteral("Reading the text in %1 photos on the %2")
                  : stage == QLatin1String("faces") ? QStringLiteral("Looking for faces in %1 photos on the %2")
                  : stage == QLatin1String("names") ? QStringLiteral("Naming the faces, in %1 steps on the %2")
                                                    : QStringLiteral("Indexing %1 photos on the %2"))
                     .arg(number(e, "total"), processor(e)));
        } else if (kind == QLatin1String("progress")) {
            update(QStringLiteral("%1 of %2 on the %3, %4 a second%5")
                       .arg(number(e, "done"), number(e, "total"), processor(e))
                       .arg(e.value(QStringLiteral("rate")).toDouble(), 0, 'f', 0)
                       .arg(timeLeft(e)));
        } else if (kind == QLatin1String("done")) {
            if (e.value(QStringLiteral("provider")).isNull())
                line(QStringLiteral("Nothing new to index; removed %1").arg(number(e, "removed")));
            else
                line(QStringLiteral("Indexed %1 photos in %2 s; removed %3")
                         .arg(number(e, "indexed"))
                         .arg(e.value(QStringLiteral("seconds")).toDouble(), 0, 'f', 0)
                         .arg(number(e, "removed")));
            if (e.value(QStringLiteral("sharpened")).toInteger() > 0)
                line(QStringLiteral("%1 were indexed again, from their thumbnail instead of a small preview")
                         .arg(number(e, "sharpened")));
            if (e.value(QStringLiteral("failed")).toInteger() > 0)
                line(QStringLiteral("%1 could not be read").arg(number(e, "failed")));
            if (e.value(QStringLiteral("skipped_no_image")).toInteger() > 0)
                line(QStringLiteral("%1 have no thumbnail or preview on this computer to index yet")
                         .arg(number(e, "skipped_no_image")));
            if (e.value(QStringLiteral("pending")).toInteger() > 0)
                line(QStringLiteral("%1 are left to index").arg(number(e, "pending")));
            const QJsonObject text = e.value(QStringLiteral("text")).toObject();
            if (!text.value(QStringLiteral("provider")).isNull() && !text.isEmpty())
                line(QStringLiteral("Read the text in %1 photos in %2 s")
                         .arg(number(text, "read"))
                         .arg(text.value(QStringLiteral("seconds")).toDouble(), 0, 'f', 0));
            if (text.value(QStringLiteral("failed")).toInteger() > 0)
                line(QStringLiteral("The text in %1 could not be read").arg(number(text, "failed")));
            if (const qint64 left = readable(text); left > 0)
                line(QStringLiteral("%1 are waiting to be read").arg(QLocale(QLocale::English).toString(left)));
            if (text.value(QStringLiteral("no_image")).toInteger() > 0)
                line(QStringLiteral("%1 that seem to hold text have no image on this computer to read")
                         .arg(number(text, "no_image")));
            const QJsonObject faces = e.value(QStringLiteral("faces")).toObject();
            if (!faces.value(QStringLiteral("provider")).isNull() && !faces.isEmpty())
                line(QStringLiteral("Found %1 faces in %2 photos in %3 s")
                         .arg(number(faces, "found"), number(faces, "read"))
                         .arg(faces.value(QStringLiteral("seconds")).toDouble(), 0, 'f', 0));
            if (faces.value(QStringLiteral("failed")).toInteger() > 0)
                line(QStringLiteral("%1 could not be looked at for faces").arg(number(faces, "failed")));
            if (const qint64 left = readable(faces); left > 0)
                line(QStringLiteral("%1 are left to look at for faces").arg(QLocale(QLocale::English).toString(left)));
        }
        std::fflush(stdout);
    }

    void end() {
        if (m_open)
            std::fputc('\n', stdout);
        m_open = false;
        std::fflush(stdout);
    }

    // After a build, and in the status: what larger images would help, and how to get them.
    void suggestFetch(const QJsonObject &event, bool forText, bool forFaces) {
        const QJsonObject text = event.value(QStringLiteral("text")).toObject();
        const QJsonObject faces = event.value(QStringLiteral("faces")).toObject();
        if (forText && text.value(QStringLiteral("needs_larger")).toInteger() > 0)
            line(QStringLiteral("%1 seem to hold text but have only a small preview here: `chitra index --fetch` downloads "
                                "larger images").arg(number(text, "needs_larger")));
        if (forText && text.value(QStringLiteral("thumbnail_only")).toInteger() > 0)
            line(QStringLiteral("%1 could be read better from a larger image: `chitra index --fetch` downloads them")
                     .arg(number(text, "thumbnail_only")));
        const qint64 forThumbs = faces.value(QStringLiteral("needs_larger")).toInteger()
            + event.value(QStringLiteral("needs_thumbnail")).toInteger();
        if (forFaces && forThumbs > 0)
            line(QStringLiteral("%1 have no thumbnail on this computer for faces or sharper search: `chitra index --fetch-thumbnails` "
                                "downloads them").arg(QLocale(QLocale::English).toString(forThumbs)));
    }

private:
    // Of those waiting, the ones the next build can read.
    static qint64 readable(const QJsonObject &stage) {
        return stage.value(QStringLiteral("waiting")).toInteger() - stage.value(QStringLiteral("needs_larger")).toInteger();
    }

    static bool isThumbnails(const QJsonObject &e) {
        return e.value(QStringLiteral("size")).toString() == QLatin1String("thumb");
    }

    static bool isFetch(const QJsonObject &e) {
        return e.value(QStringLiteral("stage")).toString() == QLatin1String("fetch");
    }

    void showFetched(const QJsonObject &e) {
        const QString outcome = e.value(QStringLiteral("outcome")).toString();
        if (const QString reason = e.value(QStringLiteral("reason")).toString(); !reason.isEmpty())
            line(QStringLiteral("Larger images can't be downloaded: %1").arg(reason));
        else if (outcome == QLatin1String("timed_out"))
            line(QStringLiteral("Stopped waiting: no download has finished for %1 minutes").arg(kFetchTimeoutSec / 60));
        if (e.value(QStringLiteral("requested")).toInteger() > 0)
            line((isThumbnails(e) ? QStringLiteral("Downloaded thumbnails of %1 photos, read the text in %2 and found %3 faces in %4")
                                  : QStringLiteral("Downloaded larger images of %1 photos, read the text in %2 and found %3 faces in %4"))
                     .arg(number(e, "fetched"), number(e, "read"), number(e, "faces_found"), number(e, "faces_read")));
        const QJsonArray failures = e.value(QStringLiteral("failures")).toArray();
        if (!failures.isEmpty())
            line(QStringLiteral("%1 could not be downloaded (the first: %2)")
                     .arg(number(e, "failed"), failures.first()[QStringLiteral("reason")].toString()));
        if (e.value(QStringLiteral("remaining")).toInteger() > 0)
            line((isThumbnails(e) ? QStringLiteral("%1 still have no thumbnail for faces or sharper search")
                                  : QStringLiteral("%1 with text still have only a thumbnail or preview"))
                     .arg(number(e, "remaining")));
        else if (outcome == QLatin1String("done"))
            line(isThumbnails(e) ? QStringLiteral("No photo is left without a thumbnail for faces or sharper search")
                                 : QStringLiteral("No photo with text is left with only a thumbnail or preview"));
    }

    void line(const QString &text) {
        end();
        out(clean(text));
    }
    void update(const QString &text) {
        if (!m_terminal)
            return;
        std::fputs(("\r\x1b[K" + clean(text).toUtf8()).constData(), stdout);
        m_open = true;
    }

    const bool m_terminal = isatty(STDOUT_FILENO);
    bool m_open = false; // the cursor is behind an updated line
};

void printStatus(const QJsonObject &s) {
    const QString index = s.value(QStringLiteral("index")).toString();
    if (index == QLatin1String("missing"))
        out(QStringLiteral("No image index yet: run `chitra index`"));
    else if (index == QLatin1String("mismatch"))
        out(QStringLiteral("The image index is from another version of Chitra: run `chitra index` to rebuild it"));
    out(QStringLiteral("Indexed:   %1 photos, %2")
            .arg(number(s, "indexed"),
                 QLocale(QLocale::English).formattedDataSize(s.value(QStringLiteral("index_bytes")).toInteger(), 0,
                                                            QLocale::DataSizeSIFormat)));
    out(QStringLiteral("To index:  %1").arg(number(s, "pending")));
    if (s.value(QStringLiteral("sharper")).toInteger() > 0)
        out(QStringLiteral("Again:     %1 (indexed from a small preview; their thumbnail is on this computer now)").arg(number(s, "sharper")));
    if (s.value(QStringLiteral("needs_thumbnail")).toInteger() > 0)
        out(QStringLiteral("Previews:  %1 (indexed from a small preview; no thumbnail on this computer yet)").arg(number(s, "needs_thumbnail")));
    out(QStringLiteral("No image:  %1 (no thumbnail or preview of them is on this computer)").arg(number(s, "no_image")));
    const QJsonObject text = s.value(QStringLiteral("text")).toObject();
    out(QStringLiteral("Text:      read in %1 (%2 from a thumbnail only), %3 waiting to be read (%4 of them for a larger image), "
                       "%5 without an image, %6 unlikely to hold any, %7 unreadable")
            .arg(number(text, "read"), number(text, "thumbnail_only"), number(text, "waiting"), number(text, "needs_larger"),
                 number(text, "no_image"), number(text, "skipped"), number(text, "failed")));
    const QJsonObject faces = s.value(QStringLiteral("faces")).toObject();
    out(QStringLiteral("Faces:     %1 in %2 photos, %3 left to look at (%4 of them for a thumbnail), %5 unreadable")
            .arg(number(faces, "found"), number(faces, "read"), number(faces, "waiting"), number(faces, "needs_larger"),
                 number(faces, "failed")));
    out(QStringLiteral("Model:     %1, %2").arg(clean(s.value(QStringLiteral("model")).toString()),
            s.value(QStringLiteral("model_downloaded")).toBool() ? QStringLiteral("downloaded")
                                                                 : QStringLiteral("not downloaded (756 MB)")));
    out(QStringLiteral("Runs on:   the %1 (%2)").arg(processor(s), clean(s.value(QStringLiteral("provider_reason")).toString())));
    if (index == QLatin1String("ok"))
        Progress().suggestFetch(s, true, true);
}

volatile sig_atomic_t g_workerPid = 0;
volatile sig_atomic_t g_stopped = 0;
int g_stopPipe[2] = {-1, -1}; // readable once stopped, for the event loop that waits for downloads

void passOnStop(int) {
    const int savedErrno = errno;
    if (g_workerPid > 0 && !g_stopped)
        kill(g_workerPid, SIGTERM);
    g_stopped = 1;
    [[maybe_unused]] const ssize_t written = write(g_stopPipe[1], "", 1);
    errno = savedErrno;
}

using ShowLine = std::function<void(const QByteArray &text, const QJsonObject &object)>;

// Runs the worker, showing each line it prints, and returns the exit code for this command.
// *last is its last line. `offline`: as for startWorker().
int runWorker(const QStringList &arguments, Progress &progress, const ShowLine &show, QJsonObject *last,
              bool offline = false) {
    QProcess worker;
    QString error;
    if (!startWorker(worker, arguments, &error, offline))
        return runtimeError(error);
    g_workerPid = sig_atomic_t(worker.processId());
    if (g_stopped) // just before the worker could be told
        kill(g_workerPid, SIGTERM);
    std::signal(SIGINT, passOnStop);
    std::signal(SIGTERM, passOnStop);
    *last = {};
    const auto readLines = [&] {
        while (worker.canReadLine()) {
            const QByteArray text = worker.readLine();
            *last = QJsonDocument::fromJson(text).object();
            show(text, *last);
        }
    };
    while (worker.waitForReadyRead(-1))
        readLines();
    g_workerPid = 0;
    worker.waitForFinished(-1);
    readLines();

    if (worker.exitStatus() == QProcess::NormalExit && worker.exitCode() == 0)
        return 0;
    if (last->contains(QStringLiteral("error")))
        return worker.exitCode();
    progress.end();
    if (g_stopped) // before the worker was up
        return kCancelled;
    return runtimeError(brokenText(worker, offline));
}

// After a build: has `fetcher` download a larger image of the photos that need one, and has the
// worker look at those again. `built` is the last event of that build, of the whole library. *goOn is
// false when asking for more is of no use now. *summary is set to the fetch_done event, which the
// caller shows: the faces are named after it, and it is the last line.
int fetchLarger(const Fetch &what, Fetcher &fetcher, const QJsonObject &built, int limit, QStringList how, bool json,
                Progress &progress, const ShowLine &show, bool *goOn, QJsonObject *summary) {
    const bool thumbnails = what.tier == chitra::CacheTier::Thumb;
    const QString size = QLatin1String(what.size);
    const auto emitEvent = [&](const QJsonObject &event) {
        show(QJsonDocument(event).toJson(QJsonDocument::Compact) + '\n', event);
    };
    // How many photos `larger` would list, of those the build that ended with `done` looked at.
    const auto needing = [&](const QJsonObject &done) {
        const QJsonValue text = done.value(QStringLiteral("text")), faces = done.value(QStringLiteral("faces"));
        return thumbnails ? faces[QStringLiteral("needs_larger")].toInteger() + done.value(QStringLiteral("needs_thumbnail")).toInteger()
                          : text[QStringLiteral("needs_larger")].toInteger() + text[QStringLiteral("thumbnail_only")].toInteger();
    };
    qint64 remaining = needing(built);
    qint64 requested = 0, fetched = 0, sharpened = 0, read = 0, facesRead = 0, facesFound = 0;
    QJsonArray failures;
    const auto finish = [&](QLatin1StringView outcome) {
        *goOn = outcome == QLatin1StringView("done");
        QJsonObject event{{QStringLiteral("event"), QStringLiteral("fetch_done")},
                          {QStringLiteral("size"), size},
                          {QStringLiteral("outcome"), outcome},
                          {QStringLiteral("requested"), requested},
                          {QStringLiteral("fetched"), fetched},
                          {QStringLiteral("failed"), failures.size()},
                          {QStringLiteral("sharpened"), sharpened},
                          {QStringLiteral("read"), read},
                          {QStringLiteral("faces_read"), facesRead},
                          {QStringLiteral("faces_found"), facesFound},
                          {QStringLiteral("remaining"), remaining},
                   {QStringLiteral("failures"), failures}};
        if (outcome == QLatin1StringView("offline") || outcome == QLatin1StringView("not_shareable"))
            event.insert(QStringLiteral("reason"), fetcher.problem());
        *summary = event;
        return 0; // the index itself is built, whatever became of the downloads
    };
    const auto cancelled = [&] {
        emitEvent({{QStringLiteral("error"),
                    QJsonObject{{QStringLiteral("code"), QStringLiteral("cancelled")},
                                {QStringLiteral("message"), QStringLiteral("Stopped; what was downloaded and read is kept")}}}});
        return kCancelled;
    };
    if (remaining == 0)
        return finish(QLatin1StringView("done"));

    QByteArray listed;
    QJsonObject lastLine;
    const int listCode = runWorker({QStringLiteral("larger"), size, QStringLiteral("--json")}, progress,
                                   [&](const QByteArray &text, const QJsonObject &object) {
        if (!object.contains(QStringLiteral("error")))
            listed = text;
        else if (!g_stopped) // cancelled() says that
            show(text, object);
    }, &lastLine, /*offline=*/true);
    if (g_stopped)
        return cancelled();
    if (listCode != 0)
        return listCode;
    const QJsonArray list = QJsonDocument::fromJson(listed).array();
    remaining = list.size();
    QVector<CachedFile> wanted;
    for (const QJsonValue &photo : list) {
        if (wanted.size() == limit)
            break;
        CachedFile file;
        file.source = photo[QStringLiteral("source")].toString();
        file.id = photo[QStringLiteral("id")].toString();
        wanted << file;
    }

    emitEvent({{QStringLiteral("event"), QStringLiteral("start")}, {QStringLiteral("stage"), QStringLiteral("fetch")},
               {QStringLiteral("size"), size}, {QStringLiteral("total"), wanted.size()}});
    const auto showProgress = [&] {
        emitEvent({{QStringLiteral("event"), QStringLiteral("progress")}, {QStringLiteral("stage"), QStringLiteral("fetch")},
                   {QStringLiteral("size"), size}, {QStringLiteral("done"), requested},
                   {QStringLiteral("total"), wanted.size()}, {QStringLiteral("failed"), failures.size()}});
    };
    QLatin1StringView outcome{"done"};
    for (qsizetype from = 0; from < wanted.size() && outcome == QLatin1StringView("done"); from += what.batch) {
        const QVector<CachedFile> batch = wanted.mid(from, what.batch);
        QStringList arguments{QStringLiteral("build"), QStringLiteral("--json-progress")};
        const qsizetype none = arguments.size();
        const Downloads end = downloadFiles(fetcher, batch, what.tier, kFetchTimeoutSec,
                                            [&](const CachedFile &file, const QString &reason) {
            if (!fetcher.problem().isEmpty()) { // it is that of every photo
                outcome = QLatin1StringView(fetcher.isNotShareable() ? "not_shareable" : "offline");
                return false;
            }
            ++requested;
            if (reason.isEmpty()) {
                ++fetched;
                arguments << QStringLiteral("--photo=") + file.id;
            } else {
                failures << QJsonObject{{QStringLiteral("id"), file.id}, {QStringLiteral("reason"), reason}};
            }
            if (requested % what.progressStep == 0 && requested < from + batch.size())
                showProgress();
            return true;
        }, g_stopPipe[0]);
        if (g_stopped)
            return cancelled();
        if (end == Downloads::TimedOut)
            outcome = QLatin1StringView("timed_out");
        if (const qsizetype looked = arguments.size() - none; looked > 0) {
            arguments << how;
            QJsonObject last;
            const int code = runWorker(arguments, progress, [&](const QByteArray &text, const QJsonObject &event) {
                const QString kind = event.value(QStringLiteral("event")).toString();
                // The GPU runtime can be needed here first, when the build before had nothing to do.
                // In JSON also how far it is: a batch of thumbnails can take minutes on a processor.
                if ((json && (kind == QLatin1String("start") || kind == QLatin1String("progress")))
                    || kind == QLatin1String("warning") || kind == QLatin1String("gpu_runtime_download")
                    || event.contains(QStringLiteral("error")))
                    show(text, event);
                if (event.value(QStringLiteral("code")).toString() == QLatin1String("gpu_runtime"))
                    how << QStringLiteral("--cpu"); // the GPU won't do for the next batch either
            }, &last);
            if (code != 0)
                return code;
            remaining += needing(last) - looked; // asking `larger` again would read the whole library
            sharpened += last.value(QStringLiteral("sharpened")).toInteger();
            read += last.value(QStringLiteral("text"))[QStringLiteral("read")].toInteger();
            facesRead += last.value(QStringLiteral("faces"))[QStringLiteral("read")].toInteger();
            facesFound += last.value(QStringLiteral("faces"))[QStringLiteral("found")].toInteger();
        }
        showProgress();
    }
    return finish(outcome);
}

} // namespace

int runIndex(const QStringList &args) {
    const QString command = QStringLiteral("index");
    QCommandLineParser parser;
    // --make-way is the app's (IndexJob): larger images leave a full cache before what the user opened.
    // --no-names too: it fetches in steps, and names once they are done (AutoIndex). And --gentle, on battery.
    for (const char *name : {"json", "help", "cpu", "fetch", "fetch-thumbnails", "make-way", "no-names", "gentle"})
        parser.addOption(QCommandLineOption(QLatin1String(name)));
    for (const char *name : {"limit", "fetch-limit"})
        parser.addOption(QCommandLineOption(QLatin1String(name), QString(), QStringLiteral("value")));
    QStringList rest = args;
    rest.removeAt(1);
    if (!parser.parse(rest))
        return usageError(command, parser.errorText());
    if (parser.isSet(QStringLiteral("help"))) {
        out(QStringLiteral(
            "Usage: chitra index [build] [--cpu] [--limit N] [--json]\n"
            "                    [--fetch] [--fetch-thumbnails] [--fetch-limit N]\n"
            "       chitra index status [--json]\n"
            "\n"
            "Indexes what your photos show, for `chitra search --text` and `--like`, then reads the\n"
            "text in screenshots and in photos that look like they hold some, for `--ocr`, and finds the\n"
            "faces in photos, for `--person`. Run it again to add new photos; Ctrl+C stops it and keeps\n"
            "what is done. Photos, and what is found in them, never leave this computer.\n"
            "\n"
            "The first run downloads the models (795 MB) and what runs them (380 MB, and 2.4 GB more\n"
            "with an NVIDIA GPU). It needs uv.\n"
            "\n"
            "  --cpu      Don't use the GPU\n"
            "  --limit    Index at most this many photos, read the text in as many and look for faces\n"
            "             in as many, newest first\n"
            "  --json     One JSON object per line as it goes\n"
            "\n"
            "Many photos have only a small preview on this computer, or a thumbnail. These download\n"
            "more with the iCloud sign-in saved in Chitra, then look at those photos again:\n"
            "\n"
            "  --fetch             Screen-size images of photos that seem to hold text: first those with\n"
            "                      only a preview, which can't be read, then those read from a thumbnail,\n"
            "                      for small print. A few MB each\n"
            "  --fetch-thumbnails  Thumbnails of photos that have none here, for faces and sharper search.\n"
            "                      About 100 kB each, so 10,000 are about 1 GB\n"
            "  --fetch-limit       Download at most this many of each in one run, newest first (default 500,\n"
            "                      up to 5000; thumbnails alone 5000, up to 100000)"));
        return 0;
    }
    const QStringList words = parser.positionalArguments();
    const QString what = words.value(0, QStringLiteral("build"));
    const bool isBuild = what == QLatin1String("build");
    if (words.size() > 1 || (!isBuild && what != QLatin1String("status")))
        return usageError(command, QStringLiteral("unexpected argument \"%1\"").arg(words.last()));
    for (const char *name : {"cpu", "limit", "fetch", "fetch-thumbnails", "fetch-limit"}) {
        if (!isBuild && parser.isSet(QLatin1String(name)))
            return usageError(command, QStringLiteral("--%1 is for building the index").arg(QLatin1String(name)));
    }
    int fetchLimit = 0; // of each kind; 0: its default
    if (parser.isSet(QStringLiteral("fetch-limit"))) {
        bool ok = false;
        fetchLimit = parser.value(QStringLiteral("fetch-limit")).toInt(&ok);
        const auto asked = std::find_if(std::begin(kFetches), std::end(kFetches),
                                        [&](const Fetch &what) { return parser.isSet(QLatin1String(what.flag)); });
        if (asked == std::end(kFetches))
            return usageError(command, QStringLiteral("--fetch-limit needs --fetch or --fetch-thumbnails"));
        if (!ok || fetchLimit < 1 || fetchLimit > asked->maxLimit) // the first has the lowest
            return usageError(command, QStringLiteral("--fetch-limit is from 1 to %1 with --%2")
                                           .arg(asked->maxLimit).arg(QLatin1String(asked->flag)));
    }

    const bool fetching = std::any_of(std::begin(kFetches), std::end(kFetches),
                                      [&](const Fetch &kind) { return parser.isSet(QLatin1String(kind.flag)); });
    QStringList arguments{what, isBuild ? QStringLiteral("--json-progress") : QStringLiteral("--json")};
    // With a fetch the photos looked at again can change the names: they come once, at the end.
    if (isBuild && (fetching || parser.isSet(QStringLiteral("no-names"))))
        arguments << QStringLiteral("--no-names");
    QStringList how; // for each build
    for (const char *flag : {"cpu", "gentle"}) {
        if (parser.isSet(QLatin1String(flag)))
            how << QStringLiteral("--%1").arg(QLatin1String(flag));
    }
    arguments << how;
    if (parser.isSet(QStringLiteral("limit"))) {
        bool ok = false;
        const int limit = parser.value(QStringLiteral("limit")).toInt(&ok);
        if (!ok || limit < 1)
            return usageError(command, QStringLiteral("--limit is 1 or more"));
        arguments << QStringLiteral("--limit") << QString::number(limit);
    }

    // Before hours of work that a later stage couldn't finish. Started by index-after-close, whose run uses the
    // library, it never upgrades (#704): it ends with the refusal, as on any other failure.
    const QString dataDir = chitra::defaultBackendOptions().dataDir;
    if (QString why; !chitra::CatalogDb(QDir(dataDir).filePath(QStringLiteral("catalog.db")))
                           .upgradeAndOpenReadOnly(&why, [&] { return chitra::whatElseUsesTheLibrary(dataDir); }))
        return runtimeError(why);

    if (pipe2(g_stopPipe, O_CLOEXEC | O_NONBLOCK) != 0)
        return runtimeError(qt_error_string());
    const bool json = parser.isSet(QStringLiteral("json"));
    Progress progress;
    const ShowLine show = [&](const QByteArray &text, const QJsonObject &event) {
        if (json) {
            std::fputs(text.constData(), stdout);
            std::fflush(stdout);
        } else if (event.contains(QStringLiteral("error"))) {
            progress.end();
            note(errorText(event.value(QStringLiteral("error")).toObject()));
        } else if (isBuild) {
            progress.show(event);
        }
    };
    QJsonObject last;
    // Only a build may download: status says what is here, also without a network.
    int code = runWorker(arguments, progress, show, &last, /*offline=*/!isBuild);
    if (code == 0 && !isBuild && !json)
        printStatus(last);
    if (code == 0 && isBuild && !json)
        progress.suggestFetch(last, !parser.isSet(QStringLiteral("fetch")), !parser.isSet(QStringLiteral("fetch-thumbnails")));
    bool goOn = true;
    QJsonObject summary; // the last fetch_done: the last line, after the names
    const auto showSummary = [&] {
        if (!summary.isEmpty())
            show(QJsonDocument(summary).toJson(QJsonDocument::Compact) + '\n', summary);
        summary = {};
    };
    Fetcher fetcher(chitra::defaultBackendOptions(), parser.isSet(QStringLiteral("make-way")));
    for (const Fetch &what : kFetches) {
        if (code == 0 && goOn && parser.isSet(QLatin1String(what.flag))) {
            showSummary();
            code = g_stopped ? kCancelled
                             : fetchLarger(what, fetcher, last, fetchLimit > 0 ? fetchLimit : what.defaultLimit,
                                           how, json, progress, show, &goOn, &summary);
        }
    }
    // The build before named nothing, and the photos looked at again lost the names of their faces if those changed:
    // they are named once, at the end. What went wrong comes after the fetch's summary, as the last line.
    if (fetching && code == 0 && !g_stopped && !parser.isSet(QStringLiteral("no-names"))) {
        QJsonObject named;
        QList<std::pair<QByteArray, QJsonObject>> failed;
        code = runWorker({QStringLiteral("name"), QStringLiteral("--json-progress")}, progress,
                         [&](const QByteArray &text, const QJsonObject &event) {
            if (event.contains(QStringLiteral("error")))
                failed.append({text, event});
            else if (event.value(QStringLiteral("event")).toString() != QLatin1String("done"))
                show(text, event);
        }, &named);
        showSummary();
        for (const auto &[text, event] : failed)
            show(text, event);
        if (code != 0 && failed.isEmpty() && json) { // it crashed or didn't start: stderr says how
            const QJsonObject error{{QStringLiteral("error"),
                                     QJsonObject{{QStringLiteral("code"), code == kCancelled ? QStringLiteral("cancelled")
                                                                                             : QStringLiteral("internal")},
                                                 {QStringLiteral("message"), QStringLiteral("Naming the faces failed")}}}};
            show(QJsonDocument(error).toJson(QJsonDocument::Compact) + '\n', error);
        }
    } else {
        showSummary();
    }
    progress.end();
    return code;
}

QString indexError(const chitra::IndexFailure &failure) {
    return errorText({{QStringLiteral("code"), failure.code}, {QStringLiteral("message"), failure.message}});
}

QByteArray askIndex(const QStringList &arguments, QString *error) {
    // Nothing to ask without an index, and starting the worker could make uv fetch its
    // runtime: a search, an agent's included, never downloads anything.
    if (!chitra::indexworker::hasIndex(chitra::defaultBackendOptions().dataDir)) {
        *error = errorText({{QStringLiteral("code"), QStringLiteral("index_missing")}});
        return {};
    }
    QProcess worker;
    if (!startWorker(worker, arguments + QStringList{QStringLiteral("--json")}, error, /*offline=*/true))
        return {};
    worker.waitForFinished(-1);
    const QByteArray result = worker.readAllStandardOutput();
    if (worker.exitStatus() == QProcess::NormalExit && worker.exitCode() == 0)
        return result;
    const QJsonObject failure = QJsonDocument::fromJson(result).object().value(QStringLiteral("error")).toObject();
    // No JSON: the worker never ran.
    *error = failure.isEmpty() ? brokenText(worker, /*offline=*/true) : errorText(failure);
    return {};
}

void keepDescriptionHelper(chitra::DescriptionHelper *helper) { keptHelper = helper; }

QByteArray describe(const QString &text, QString *error) {
    using chitra::DescriptionHelper, chitra::IndexProblem;
    if (!keptHelper)
        return askIndex({QStringLiteral("embed"), QStringLiteral("--text=") + text}, error);
    chitra::indexworker::Command command;
    if (!findWorker(DescriptionHelper::arguments(), /*offline=*/true, &command, error))
        return {};
    QByteArray vector;
    QEventLoop loop;
    QObject::connect(keptHelper, &DescriptionHelper::answered, &loop, [&](const QByteArray &json) {
        vector = json;
        loop.quit();
    });
    QObject::connect(keptHelper, &DescriptionHelper::failed, &loop, [&](IndexProblem problem, const QString &detail) {
        const char *code = problem == IndexProblem::NoIndex ? "index_missing" : problem == IndexProblem::OtherVersion ? "index_mismatch" : "";
        *error = errorText({{QStringLiteral("code"), QLatin1String(code)}, {QStringLiteral("message"), detail}});
        if (problem == IndexProblem::NoRuntime)
            *error += QLatin1String(kNoRuntime);
        loop.quit();
    });
    // From inside the loop: a remembered description is answered at once.
    QMetaObject::invokeMethod(&loop, [&] { keptHelper->ask(text, command); }, Qt::QueuedConnection);
    loop.exec();
    return vector;
}

} // namespace cli
