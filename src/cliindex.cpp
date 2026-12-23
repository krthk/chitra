// `chitra index`, and the image index's side of `chitra search --text`, `--like` and `--ocr`,
// and of `chitra info --ocr` (#435, #445).
// The work is done by share/index/chitra_index.py, one process per command; its contract is
// in docs/architecture.md, "Image index". Nothing else in Chitra starts it.

#include "clicatalog.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QProcess>
#include <QStandardPaths>

#include <csignal>
#include <cstdio>

#include <sys/prctl.h>
#include <unistd.h>

#include "backend.h"

namespace cli {

namespace {

constexpr int kCancelled = 130;

// Starts the worker; its stderr is this command's. False when it can't, with the reason.
bool startWorker(QProcess &worker, const QStringList &arguments, QString *error, bool offline = false) {
    // The whole command, for tests: they have no uv, and use a stand-in for the model.
    QStringList command = QProcess::splitCommand(qEnvironmentVariable("CHITRA_INDEX_WORKER"));
    if (command.isEmpty()) {
        QString script;
        for (const char *path : {"../share/chitra/index/chitra_index.py", "../stage/share/chitra/index/chitra_index.py",
                                 "../share/index/chitra_index.py", "../../share/index/chitra_index.py",
                                 "/usr/share/chitra/index/chitra_index.py"}) {
            const QFileInfo file(QDir(QCoreApplication::applicationDirPath()), QLatin1String(path));
            if (file.isFile()) {
                script = QDir::cleanPath(file.absoluteFilePath());
                break;
            }
        }
        if (script.isEmpty()) {
            *error = QStringLiteral("could not find chitra_index.py, which should be installed with Chitra; reinstall it");
            return false;
        }
        const QString uv = QStandardPaths::findExecutable(QStringLiteral("uv"));
        if (uv.isEmpty()) {
            *error = QStringLiteral("the image index needs uv, which isn't installed or not on PATH. "
                                    "On Arch: sudo pacman -S uv. Elsewhere: https://docs.astral.sh/uv/");
            return false;
        }
        command = {uv, QStringLiteral("run"), QStringLiteral("--script"), script};
        if (offline) // uv would otherwise fetch a runtime that was cleaned from its cache
            command.insert(2, QStringLiteral("--offline"));
    }

    const chitra::Backend::Options paths = chitra::Backend::defaultOptions();
    command << arguments << QStringLiteral("--data-dir") << paths.dataDir << QStringLiteral("--cache-dir") << paths.cacheDir;
    worker.setProgram(command.takeFirst());
    worker.setArguments(command);
    worker.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    worker.setStandardInputFile(QProcess::nullDevice());
    worker.setChildProcessModifier([parent = getpid()] {
        // Ctrl+C reaches only this command, which passes it on once: a second signal could
        // interrupt the worker while it stops. If this command is killed, the worker stops too,
        // also when that happened before the request for the signal was in place.
        setsid();
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent)
            _exit(kCancelled);
    });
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
    if (code == QLatin1String("index_mismatch"))
        return QStringLiteral("the image index is from another version of Chitra: run `chitra index` to rebuild it");
    if (code == QLatin1String("not_indexed"))
        return message + QStringLiteral(": run `chitra index` to add new photos");
    return message;
}

// What to say when the worker ended without the JSON it owes; uv's own message is on stderr.
QString brokenText(const QProcess &worker) {
    return worker.exitStatus() == QProcess::NormalExit
        ? QStringLiteral("the image index worker failed (exit code %1)").arg(worker.exitCode())
        : QStringLiteral("the image index worker was killed");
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
        } else if (kind == QLatin1String("start")) {
            line((e.value(QStringLiteral("stage")).toString() == QLatin1String("text")
                      ? QStringLiteral("Reading the text in %1 photos on the %2")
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
            if (e.value(QStringLiteral("failed")).toInteger() > 0)
                line(QStringLiteral("%1 could not be read").arg(number(e, "failed")));
            if (e.value(QStringLiteral("skipped_no_image")).toInteger() > 0)
                line(QStringLiteral("%1 have no thumbnail on this computer yet; run this again once Chitra has downloaded them")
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
            if (text.value(QStringLiteral("waiting")).toInteger() > 0)
                line(QStringLiteral("%1 are left to read").arg(number(text, "waiting")));
        }
        std::fflush(stdout);
    }

    void end() {
        if (m_open)
            std::fputc('\n', stdout);
        m_open = false;
        std::fflush(stdout);
    }

private:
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
    out(QStringLiteral("No image:  %1 (their thumbnails aren't on this computer yet)").arg(number(s, "no_image")));
    const QJsonObject text = s.value(QStringLiteral("text")).toObject();
    out(QStringLiteral("Text:      read in %1 (%2 from a thumbnail only), %3 waiting, %4 unlikely to hold any, %5 unreadable")
            .arg(number(text, "read"), number(text, "thumbnail_only"), number(text, "waiting"), number(text, "skipped"),
                 number(text, "failed")));
    out(QStringLiteral("Model:     %1, %2").arg(clean(s.value(QStringLiteral("model")).toString()),
            s.value(QStringLiteral("model_downloaded")).toBool() ? QStringLiteral("downloaded")
                                                                 : QStringLiteral("not downloaded (755 MB)")));
    out(QStringLiteral("Runs on:   the %1 (%2)").arg(processor(s), clean(s.value(QStringLiteral("provider_reason")).toString())));
}

volatile sig_atomic_t g_workerPid = 0;
volatile sig_atomic_t g_stopped = 0;

void passOnStop(int) {
    if (g_workerPid > 0 && !g_stopped)
        kill(g_workerPid, SIGTERM);
    g_stopped = 1;
}

} // namespace

int runIndex(const QStringList &args) {
    const QString command = QStringLiteral("index");
    QCommandLineParser parser;
    for (const char *name : {"json", "help", "cpu"})
        parser.addOption(QCommandLineOption(QLatin1String(name)));
    parser.addOption(QCommandLineOption(QStringLiteral("limit"), QString(), QStringLiteral("value")));
    QStringList rest = args;
    rest.removeAt(1);
    if (!parser.parse(rest))
        return usageError(command, parser.errorText());
    if (parser.isSet(QStringLiteral("help"))) {
        out(QStringLiteral(
            "Usage: chitra index [build] [--cpu] [--limit N] [--json]\n"
            "       chitra index status [--json]\n"
            "\n"
            "Indexes what your photos show, for `chitra search --text` and `--like`, then reads the\n"
            "text in screenshots and in photos that look like they hold some, for `--ocr`. Run it again\n"
            "to add new photos; Ctrl+C stops it and keeps what is done. Photos never leave this computer.\n"
            "\n"
            "The first run downloads the model (755 MB) and what runs it (380 MB, and 2.4 GB more\n"
            "with an NVIDIA GPU). It needs uv.\n"
            "\n"
            "  --cpu      Don't use the GPU\n"
            "  --limit    Index at most this many photos, and read the text in as many, newest first\n"
            "  --json     One JSON object per line as it goes"));
        return 0;
    }
    const QStringList words = parser.positionalArguments();
    const QString what = words.value(0, QStringLiteral("build"));
    const bool isBuild = what == QLatin1String("build");
    if (words.size() > 1 || (!isBuild && what != QLatin1String("status")))
        return usageError(command, QStringLiteral("unexpected argument \"%1\"").arg(words.last()));
    if (!isBuild && (parser.isSet(QStringLiteral("cpu")) || parser.isSet(QStringLiteral("limit"))))
        return usageError(command, QStringLiteral("--cpu and --limit are for building the index"));

    QStringList arguments{what, isBuild ? QStringLiteral("--json-progress") : QStringLiteral("--json")};
    if (parser.isSet(QStringLiteral("cpu")))
        arguments << QStringLiteral("--cpu");
    if (parser.isSet(QStringLiteral("limit"))) {
        bool ok = false;
        const int limit = parser.value(QStringLiteral("limit")).toInt(&ok);
        if (!ok || limit < 1)
            return usageError(command, QStringLiteral("--limit is 1 or more"));
        arguments << QStringLiteral("--limit") << QString::number(limit);
    }

    QProcess worker;
    QString error;
    if (!startWorker(worker, arguments, &error))
        return runtimeError(error);
    g_workerPid = sig_atomic_t(worker.processId());
    std::signal(SIGINT, passOnStop);
    std::signal(SIGTERM, passOnStop);

    const bool json = parser.isSet(QStringLiteral("json"));
    Progress progress;
    QJsonObject last;
    const auto readLines = [&] {
        while (worker.canReadLine()) {
            const QByteArray text = worker.readLine();
            last = QJsonDocument::fromJson(text).object();
            if (json) {
                std::fputs(text.constData(), stdout);
                std::fflush(stdout);
            } else if (isBuild) {
                progress.show(last);
            }
        }
    };
    while (worker.waitForReadyRead(-1))
        readLines();
    worker.waitForFinished(-1);
    readLines();
    progress.end();

    const QJsonObject failure = last.value(QStringLiteral("error")).toObject();
    if (worker.exitStatus() == QProcess::NormalExit && worker.exitCode() == 0) {
        if (!isBuild && !json)
            printStatus(last);
        return 0;
    }
    if (failure.isEmpty()) {
        if (g_stopped) // before the worker was up
            return kCancelled;
        return runtimeError(brokenText(worker));
    }
    if (!json)
        note(errorText(failure));
    return worker.exitCode();
}

QByteArray askIndex(const QStringList &arguments, QString *error) {
    // Nothing to ask without an index, and starting the worker could make uv fetch its
    // runtime: a search, an agent's included, never downloads anything.
    if (!QFileInfo::exists(QDir(chitra::Backend::defaultOptions().dataDir).filePath(QStringLiteral("index.db")))) {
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
    // No JSON: the worker never ran. Offline, that is uv without the runtime it once installed.
    *error = failure.isEmpty()
        ? brokenText(worker) + QStringLiteral("; if uv's cache was cleaned, `chitra index` installs the worker's runtime again")
        : errorText(failure);
    return {};
}

} // namespace cli
