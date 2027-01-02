// `chitra index`, and what `chitra search --text` and `chitra info --ocr` ask the image index worker
// (#435, #445, #446). The rest of a search is read from the index itself (IndexReader).
// The work is done by share/index/chitra_index.py, one process per command (but see keepHelpers()); its contract is
// in docs/architecture.md, "Image index". (The search field asks it too: SearchController.) `--fetch` and
// `--fetch-thumbnails` have images large enough to read downloaded (clifetch.h).

#include "clicatalog.h"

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
#include <climits>
#include <csignal>
#include <cstdio>
#include <functional>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

#include "backendoptions.h"
#include "catalogdb.h"
#include "clifetch.h"
#include "indexworker.h"
#include "workerhelper.h"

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

chitra::DescriptionHelper *keptDescriber = nullptr;
chitra::CheckHelper *keptChecker = nullptr;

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
    // goesOn: more builds follow for the text that the last one left. fetches: after downloads.
    explicit Progress(bool goesOn = false, bool fetches = false) : m_goesOn(goesOn), m_fetches(fetches) {}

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
            lineIfAny(e, "sharpened", QStringLiteral("%1 were indexed again, from their thumbnail instead of a small preview"));
            lineIfAny(e, "failed", QStringLiteral("%1 could not be read"));
            lineIfAny(e, "skipped_no_image", QStringLiteral("%1 have no thumbnail or preview on this computer to index yet"));
            lineIfAny(e, "pending", QStringLiteral("%1 are left to index"));
            const QJsonObject text = e.value(QStringLiteral("text")).toObject();
            if (!text.value(QStringLiteral("provider")).isNull() && !text.isEmpty())
                line(QStringLiteral("Read the text in %1 photos in %2 s")
                         .arg(number(text, "read"))
                         .arg(text.value(QStringLiteral("seconds")).toDouble(), 0, 'f', 0));
            lineIfAny(text, "failed", QStringLiteral("The text in %1 could not be read"));
            if (const qint64 left = readable(text); left > 0) {
                const bool others = text.value(QStringLiteral("others")).toInteger() > 0;
                line((m_goesOn && text.value(QStringLiteral("more")).toBool() ? QStringLiteral("%1 more are read next; Ctrl+C keeps what is done")
                      : m_goesOn && m_fetches && others                      ? QStringLiteral("%1 more are read after the downloads")
                                                                             : QStringLiteral("%1 are waiting to be read"))
                         .arg(QLocale(QLocale::English).toString(left)));
            }
            m_fetches = false; // this was the build before them
            lineIfAny(text, "no_image", QStringLiteral("%1 that seem to hold text have no image on this computer to read"));
            const QJsonObject faces = e.value(QStringLiteral("faces")).toObject();
            if (!faces.value(QStringLiteral("provider")).isNull() && !faces.isEmpty())
                line(QStringLiteral("Found %1 faces in %2 photos in %3 s")
                         .arg(number(faces, "found"), number(faces, "read"))
                         .arg(faces.value(QStringLiteral("seconds")).toDouble(), 0, 'f', 0));
            lineIfAny(faces, "failed", QStringLiteral("%1 could not be looked at for faces"));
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

    // For the counts that matter only when there are any.
    void lineIfAny(const QJsonObject &e, const char *name, const QString &text) {
        if (e.value(QLatin1String(name)).toInteger() > 0)
            line(text.arg(number(e, name)));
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

    const bool m_goesOn;
    bool m_fetches; // they are still to come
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
    out(QStringLiteral("Text:      read in %1 (%2 could be read better from a larger image), %3 waiting to be read (%4 of them for a "
                       "larger image), %5 without an image, %6 without a thumbnail yet, %7 unreadable")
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

// Of builds that go on with the same photos, what is shown as text: as if it were one.
class Sum {
public:
    // Empty: nothing, as more of them follow.
    QJsonObject of(QJsonObject event) {
        const QString kind = event.value(QStringLiteral("event")).toString();
        if (kind == QLatin1String("start") && event.value(QStringLiteral("stage")).toString() == QLatin1String("text"))
            return std::exchange(m_started, true) ? QJsonObject() : event;
        if (kind != QLatin1String("done"))
            return event;
        for (const QString &part : {QStringLiteral("text"), QStringLiteral("faces")})
            event[part] = with(m_before.value(part).toObject(), event.value(part).toObject());
        event[QStringLiteral("removed")] = m_before.value(QStringLiteral("removed")).toInteger()
                                           + event.value(QStringLiteral("removed")).toInteger();
        m_before = {};
        if (event.value(QStringLiteral("text"))[QLatin1String("more")].toBool() && event.value(QStringLiteral("provider")).isNull()) {
            m_before = event; // nothing new indexed
            return {};
        }
        return event;
    }
    // Of the builds that weren't shown, when no more come: the next was stopped or failed. Empty: of none.
    QJsonObject rest() {
        QJsonObject text = m_before.value(QStringLiteral("text")).toObject();
        if (!m_before.isEmpty()) {
            text[QStringLiteral("more")] = false;
            m_before[QStringLiteral("text")] = text;
        }
        return std::exchange(m_before, {});
    }

private:
    // What a build says it did, and those before it; what is left is as it says.
    static QJsonObject with(const QJsonObject &before, QJsonObject now) {
        if (before.isEmpty())
            return now;
        const auto of = [](const QJsonObject &part, const char *name) { return part.value(QLatin1String(name)).toDouble(); };
        for (const char *name : {"read", "found", "seconds"})
            now[QLatin1String(name)] = of(before, name) + of(now, name);
        now[QStringLiteral("failed")] = of(before, "failed") - of(before, "later") + of(now, "failed"); // those it tried again count once
        if (now.value(QStringLiteral("provider")).isNull())
            now[QStringLiteral("provider")] = before.value(QStringLiteral("provider"));
        return now;
    }

    bool m_started = false;
    QJsonObject m_before; // the last that wasn't shown
};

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
int fetchLarger(const Fetch &what, Fetcher &fetcher, const QJsonObject &built, int limit, const QStringList &how, bool json,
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
    // --make-way is the app's (IndexJob): larger images leave a full cache before what the user opened.
    // --no-names too: it fetches in steps, and does what comes last in a build once they are done (AutoIndex). And --once: it builds again itself, after
    // whatever else there is by then. And --gentle, on battery.
    CommandLine line(args, {"json", "cpu", "fetch", "fetch-thumbnails", "make-way", "no-names", "once", "gentle"}, {"limit", "fetch-limit"});
    if (const auto ended = line.parse(QStringLiteral(
            "Usage: chitra index [build] [--cpu] [--limit N] [--json]\n"
            "                    [--fetch] [--fetch-thumbnails] [--fetch-limit N]\n"
            "       chitra index status [--json]\n"
            "\n"
            "Indexes what your photos show, for `chitra search --text` and `--like`, reads the text in\n"
            "them, for `--ocr`, and finds the faces, for `--person`. Screenshots and photos that look\n"
            "like they hold text are read first, all others last: without a GPU that can take hours, and\n"
            "all else is ready before. Run it again to add new photos; Ctrl+C stops it and keeps what is\n"
            "done. Photos, and what is found in them, never leave this computer.\n"
            "\n"
            "The first run downloads the models (795 MB) and what runs them (380 MB, and 2.4 GB more\n"
            "with an NVIDIA GPU). It needs uv.\n"
            "\n"
            "  --cpu      Don't use the GPU\n"
            "  --limit    Index at most this many photos, read the text in as many that look like they hold\n"
            "             some and in as many others, and look for faces in as many, newest first. It ends\n"
            "             after that, or after two minutes of the others; `chitra index status` counts what is left\n"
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
            "                      up to 5000; thumbnails alone 5000, up to 100000)")))
        return *ended;
    const QStringList words = line.words();
    const QString what = words.value(0, QStringLiteral("build"));
    const bool isBuild = what == QLatin1String("build");
    if (words.size() > 1 || (!isBuild && what != QLatin1String("status")))
        return usageError(command, QStringLiteral("unexpected argument \"%1\"").arg(words.last()));
    for (const char *name : {"cpu", "limit", "fetch", "fetch-thumbnails", "fetch-limit"}) {
        if (!isBuild && line.given(name))
            return usageError(command, QStringLiteral("--%1 is for building the index").arg(QLatin1String(name)));
    }
    int fetchLimit = 0; // of each kind; 0: its default
    if (line.given("fetch-limit")) {
        const auto asked = std::find_if(std::begin(kFetches), std::end(kFetches),
                                        [&](const Fetch &what) { return line.given(what.flag); });
        if (asked == std::end(kFetches))
            return usageError(command, QStringLiteral("--fetch-limit needs --fetch or --fetch-thumbnails"));
        if (!line.number("fetch-limit", 1, asked->maxLimit, &fetchLimit)) // the first has the lowest
            return usageError(command, QStringLiteral("--fetch-limit is from 1 to %1 with --%2")
                                           .arg(asked->maxLimit).arg(QLatin1String(asked->flag)));
    }

    const bool fetching = std::any_of(std::begin(kFetches), std::end(kFetches),
                                      [&](const Fetch &kind) { return line.given(kind.flag); });
    QStringList arguments{what, isBuild ? QStringLiteral("--json-progress") : QStringLiteral("--json")};
    // With a fetch the photos looked at again can change the names: they come once, at the end.
    if (isBuild && (fetching || line.given("no-names")))
        arguments << QStringLiteral("--no-names");
    QStringList how; // for each build
    for (const char *flag : {"cpu", "gentle"}) {
        if (line.given(flag))
            how << QStringLiteral("--%1").arg(QLatin1String(flag));
    }
    arguments << how;
    int limit = 0;
    if (!line.number("limit", 1, INT_MAX, &limit))
        return usageError(command, QStringLiteral("--limit is 1 or more"));
    if (limit > 0)
        arguments << QStringLiteral("--limit") << QString::number(limit);

    // Before hours of work that a later stage couldn't finish. Started by index-after-close, whose run uses the
    // library, it never upgrades (#704): it ends with the refusal, as on any other failure.
    const QString dataDir = chitra::defaultBackendOptions().dataDir;
    if (QString why; !chitra::CatalogDb(QDir(dataDir).filePath(QStringLiteral("catalog.db")))
                           .upgradeAndOpenReadOnly(&why, [&] { return chitra::whatElseUsesTheLibrary(dataDir); }))
        return runtimeError(why);

    if (pipe2(g_stopPipe, O_CLOEXEC | O_NONBLOCK) != 0)
        return runtimeError(qt_error_string());
    const bool json = line.given("json");
    // A build reads the photos that don't look like they hold text only for a while, so that new ones, and here the
    // downloads, don't wait for them (#993): more builds read the rest.
    const bool goesOn = isBuild && limit == 0 && !line.given("once") && !line.given("no-names");
    Progress progress(goesOn, fetching);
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
        // Its software can't be installed, or it failed: it won't do for the builds that follow either.
        if (event.value(QStringLiteral("code")).toString() == QLatin1String("gpu_runtime") && !how.contains(QStringLiteral("--cpu")))
            how << QStringLiteral("--cpu");
    };
    QJsonObject last;
    // Only a build may download: status says what is here, also without a network.
    int code = runWorker(arguments, progress, show, &last, /*offline=*/!isBuild);
    if (code == 0 && !isBuild && !json)
        printStatus(last);
    if (code == 0 && isBuild && !json)
        progress.suggestFetch(last, !line.given("fetch"), !line.given("fetch-thumbnails"));
    bool goOn = true;
    QJsonObject summary; // the last fetch_done: the last line, after the names
    const auto showSummary = [&] {
        if (!summary.isEmpty())
            show(QJsonDocument(summary).toJson(QJsonDocument::Compact) + '\n', summary);
        summary = {};
    };
    Fetcher fetcher(chitra::defaultBackendOptions(), line.given("make-way"));
    bool newThumbnails = false;
    for (const Fetch &what : kFetches) {
        if (code == 0 && goOn && line.given(what.flag)) {
            showSummary();
            code = g_stopped ? kCancelled
                             : fetchLarger(what, fetcher, last, fetchLimit > 0 ? fetchLimit : what.defaultLimit,
                                           how, json, progress, show, &goOn, &summary);
            newThumbnails |= what.tier == chitra::CacheTier::Thumb && summary.value(QStringLiteral("fetched")).toInteger() > 0;
        }
    }
    // The build before named nothing, and the photos looked at again lost the names of their faces if those changed:
    // they are named once, at the end. What went wrong comes after the fetch's summary, as the last line.
    const bool naming = fetching && !line.given("no-names");
    // The build that got no further with the text of the others is the last. With a fetch the build before left them all
    // out, and there can be more among the thumbnails just downloaded.
    const auto hasMore = [&last] { return last.value(QStringLiteral("text"))[QLatin1String("more")].toBool(); };
    // With a limit it is one build, and only if that left nothing over for which the limit was too low: all else comes first.
    const auto belowLimit = [&](const QJsonValue &part) {
        qint64 tried = 0;
        for (const char *name : {"indexed", "sharpened", "read", "failed"})
            tried += part[QLatin1String(name)].toInteger();
        return tried < limit;
    };
    const bool onceMore = limit > 0 && fetching && !line.given("once") && !line.given("no-names") && belowLimit(last)
        && belowLimit(last.value(QStringLiteral("text"))) && belowLimit(last.value(QStringLiteral("faces")));
    bool readsOn = (goesOn || onceMore)
        && (newThumbnails || hasMore() || (fetching && last.value(QStringLiteral("text"))[QLatin1String("others")].toInteger() > 0));
    if (code == 0 && !g_stopped && (naming || readsOn)) {
        const char *failure = "Naming the faces failed";
        QList<std::pair<QByteArray, QJsonObject>> failed;
        const auto run = [&](const QStringList &arguments, QJsonObject *last, const ShowLine &showEvent) {
            return runWorker(arguments, progress, [&](const QByteArray &text, const QJsonObject &event) {
                if (event.contains(QStringLiteral("error")))
                    failed.append({text, event});
                else
                    showEvent(text, event);
            }, last);
        };
        if (naming) {
            QJsonObject named;
            code = run({QStringLiteral("name"), QStringLiteral("--json-progress")}, &named, [&](const QByteArray &text, const QJsonObject &event) {
                if (event.value(QStringLiteral("event")).toString() != QLatin1String("done"))
                    show(text, event);
            });
        }
        QStringList bounds;
        if (onceMore)
            bounds << QStringLiteral("--limit") << QString::number(limit);
        Sum sum;
        for (; code == 0 && readsOn; readsOn = goesOn && hasMore()) {
            failure = "Reading the text in photos failed";
            code = run(QStringList{QStringLiteral("build"), QStringLiteral("--json-progress")} << how << bounds, &last, [&](const QByteArray &text, const QJsonObject &event) {
                if (json)
                    show(text, event);
                else if (const QJsonObject shown = sum.of(event); !shown.isEmpty())
                    show(text, shown);
            });
        }
        if (const QJsonObject rest = sum.rest(); !rest.isEmpty())
            show({}, rest);
        showSummary();
        for (const auto &[text, event] : failed)
            show(text, event);
        if (code != 0 && failed.isEmpty() && json) { // it crashed or didn't start: stderr says how
            const QJsonObject error{{QStringLiteral("error"),
                                     QJsonObject{{QStringLiteral("code"), code == kCancelled ? QStringLiteral("cancelled")
                                                                                             : QStringLiteral("internal")},
                                                 {QStringLiteral("message"), QLatin1String(failure)}}}};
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

void keepHelpers(chitra::DescriptionHelper *describer, chitra::CheckHelper *checker) {
    keptDescriber = describer;
    keptChecker = checker;
}

// What the helper answers when it is asked. Empty when it can't, with the reason.
static QByteArray answerOf(chitra::WorkerHelper &helper, const std::function<void()> &ask, chitra::IndexProblem *problem, QString *detail) {
    QByteArray answer;
    QEventLoop loop;
    QObject::connect(&helper, &chitra::WorkerHelper::answered, &loop, [&](const QByteArray &json) {
        answer = json;
        loop.quit();
    });
    QObject::connect(&helper, &chitra::WorkerHelper::failed, &loop, [&](chitra::IndexProblem why, const QString &more) {
        *problem = why;
        *detail = more;
        loop.quit();
    });
    // From inside the loop: a remembered question is answered at once.
    QMetaObject::invokeMethod(&loop, ask, Qt::QueuedConnection);
    loop.exec();
    return answer;
}

QByteArray describe(const QString &text, QString *error) {
    using chitra::DescriptionHelper, chitra::IndexProblem;
    if (!keptDescriber)
        return askIndex({QStringLiteral("embed"), QStringLiteral("--text=") + text}, error);
    chitra::indexworker::Command command;
    if (!findWorker(DescriptionHelper::arguments(), /*offline=*/true, &command, error))
        return {};
    IndexProblem problem = IndexProblem::None;
    QString detail;
    const QByteArray vector = answerOf(*keptDescriber, [&] { keptDescriber->ask(text, command); }, &problem, &detail);
    if (problem != IndexProblem::None) {
        const char *code = problem == IndexProblem::NoIndex ? "index_missing" : problem == IndexProblem::OtherVersion ? "index_mismatch" : "";
        *error = errorText({{QStringLiteral("code"), QLatin1String(code)}, {QStringLiteral("message"), detail}});
        if (problem == IndexProblem::NoRuntime)
            *error += QLatin1String(kNoRuntime);
    }
    return vector;
}

bool checkPhotos(const QString &text, const QStringList &photos, QList<chitra::Likely> *likely, QString *error) {
    using chitra::CheckHelper, chitra::IndexProblem;
    chitra::indexworker::Command command;
    if (!findWorker(CheckHelper::arguments(), /*offline=*/true, &command, error))
        return false;
    // For one search too: it gives up on a worker that hangs, and ends all of its processes.
    std::optional<CheckHelper> own;
    CheckHelper &checker = keptChecker ? *keptChecker : own.emplace();
    IndexProblem problem = IndexProblem::None;
    QString detail;
    *likely = CheckHelper::likely(answerOf(checker, [&] { checker.ask(text, photos, command); }, &problem, &detail));
    switch (problem) {
    case IndexProblem::None:
        return true;
    case IndexProblem::NoChecker:
        *error = QStringLiteral("the model that checks photos isn't ready on this computer: turn on “More accurate search” in Chitra's Preferences, "
                                "which downloads it");
        return false;
    case IndexProblem::NoRuntime: // the description had its own just before
        *error = QStringLiteral("the software that runs the model that checks photos isn't on this computer, perhaps because uv's "
                                "cache was cleaned. Search without --check");
        return false;
    case IndexProblem::GpuBusy:
        *error = detail + QStringLiteral(". Try again later, or search without --check");
        return false;
    default:
        *error = detail + QStringLiteral(". Search without --check");
        return false;
    }
}

} // namespace cli
