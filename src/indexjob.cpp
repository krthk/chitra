#include "indexjob.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QProcess>

#include <algorithm>
#include <cmath>
#include <utility>

#include <csignal>
#include <poll.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace chitra {

namespace {

// The window is going away: long enough for the worker to finish the photo it is at.
constexpr int kQuitMs = 3000;

QList<pid_t> childrenOf(pid_t pid) {
    QList<pid_t> out;
    QFile list(QStringLiteral("/proc/%1/task/%1/children").arg(pid));
    if (list.open(QIODevice::ReadOnly)) {
        const QList<QByteArray> children = list.readAll().simplified().split(' ');
        for (const QByteArray &child : children) {
            if (const pid_t id = child.toInt(); id > 1)
                out << id << childrenOf(id);
        }
    }
    return out;
}

// `chitra index`, uv and the worker. Returns once they are gone: a killed process isn't at once.
void killAll(QProcess *process) {
    const QList<pid_t> below = childrenOf(pid_t(process->processId()));
    QList<pollfd> alive;
    for (const pid_t pid : below) {
        if (const int fd = int(syscall(SYS_pidfd_open, pid, 0)); fd >= 0)
            alive << pollfd{fd, POLLIN, 0};
        ::kill(pid, SIGKILL);
    }
    process->kill();
    process->waitForFinished(-1);
    for (pollfd &one : alive) {
        ::poll(&one, 1, kQuitMs);
        ::close(one.fd);
    }
}

QString sized(qint64 bytes) {
    return QLocale().formattedDataSize(bytes, bytes < 1'000'000'000 ? 0 : 1, QLocale::DataSizeSIFormat);
}

} // namespace

IndexJob::IndexJob(const IndexQuestion::Paths &paths, const QStringList &command, std::function<bool()> canDownload,
                   std::function<bool()> mayRun, QObject *parent)
    : QObject(parent), m_paths(paths), m_command(command), m_canDownload(std::move(canDownload)),
      m_mayRun(std::move(mayRun)) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
    connect(&m_question, &IndexQuestion::answered, this,
            [this](const QByteArray &json) { takeStatus(QJsonDocument::fromJson(json).object()); });
    connect(&m_question, &IndexQuestion::failed, this, [this](IndexProblem problem, const QString &detail) {
        if (problem != IndexProblem::NoRuntime) {
            emit logged(QStringLiteral("Asking about the image index failed: %1").arg(detail));
            setPlan({{QStringLiteral("ready"), true}, {QStringLiteral("problem"), QStringLiteral("failed")}});
            return;
        }
        // The worker can't even say what is here: its own software has to come first. The models may
        // be: they stay when uv's cache is cleaned.
        setPlan({{QStringLiteral("ready"), true},
                 {QStringLiteral("setup"), true},
                 {QStringLiteral("download"), indexworker::kRuntimeBytes + indexworker::kModelBytes},
                 {QStringLiteral("atMost"), true},
                 {QStringLiteral("gpuDownload"), indexworker::kGpuRuntimeBytes},
                 {QStringLiteral("gpu"), QStringLiteral("unknown")}});
    });
}

IndexJob::~IndexJob() {
    m_pool.waitForDone();
    if (m_process) {
        // Not left to itself: it could outlive the app, should it be stuck.
        m_process->disconnect(this);
        if (!m_stopping)
            indexworker::stop(*m_process);
        if (!m_process->waitForFinished(kQuitMs))
            killAll(m_process);
        delete std::exchange(m_process, nullptr);
    }
    if (const auto then = std::exchange(m_then, nullptr))
        then();
}

void IndexJob::abandon() {
    cancelCheck();
    if (m_then)
        return; // it is stopping, and what waits for that needs to know when
    if (QProcess *process = std::exchange(m_process, nullptr)) {
        // It passes SIGTERM on to the worker, and nobody waits for them: should this process be
        // gone first, the kernel tells both.
        process->disconnect(this);
        process->setParent(QCoreApplication::instance());
        connect(process, &QProcess::finished, process, &QObject::deleteLater);
        indexworker::stop(*process);
        m_stopping = false;
        emit runningChanged();
        emit abandoned();
    }
}

void IndexJob::stopThen(std::function<void()> then) {
    cancelCheck();
    if (!m_process) {
        then();
        return;
    }
    m_then = std::move(then);
    stop();
}

void IndexJob::setPlan(QVariantMap plan) {
    m_plan = std::move(plan);
    emit planChanged();
}

void IndexJob::check(const QString &kind) {
    m_kind = kind;
    const int generation = ++m_generation;
    m_question.stop();
    setPlan({{QStringLiteral("ready"), false}});
    if (m_paths.sampleLibrary || m_command.isEmpty()) {
        setPlan({{QStringLiteral("ready"), true}, {QStringLiteral("problem"), QStringLiteral("failed")}});
        return;
    }
    m_pool.start([this, generation, paths = m_paths] {
        // offline: asking must not download what the user hasn't agreed to yet.
        const indexworker::Command command = indexworker::command(
            {QStringLiteral("status"), QStringLiteral("--json")}, paths.dataDir, paths.cacheDir, /*offline=*/true);
        QMetaObject::invokeMethod(this, [this, generation, command] {
            if (generation != m_generation)
                return;
            using Problem = indexworker::Command::Problem;
            if (command.problem == Problem::None) {
                m_question.ask(command, /*background=*/m_kind == QLatin1String("all")); // the sheet's user waits
                return;
            }
            if (command.problem != Problem::NoUv)
                emit logged(QStringLiteral("Asking about the image index failed: could not find chitra_index.py"));
            setPlan({{QStringLiteral("ready"), true},
                     {QStringLiteral("problem"), command.problem == Problem::NoUv ? QStringLiteral("no-uv")
                                                                                  : QStringLiteral("failed")}});
        }, Qt::QueuedConnection);
    });
}

void IndexJob::cancelCheck() {
    ++m_generation;
    m_question.stop();
    m_plan.clear();
    emit planChanged();
}

void IndexJob::takeStatus(const QJsonObject &status) {
    const auto of = [&](const char *stage, const char *name) {
        return status.value(QLatin1String(stage))[QLatin1String(name)].toInteger();
    };
    const qint64 missing = of("missing_bytes", "model") + of("missing_bytes", "face_model");
    // Without a model an index can't be searched, whatever is in it.
    const bool setup = missing > 0 || status.value(QStringLiteral("index")).toString() != QLatin1String("ok");
    const bool gpu = status.value(QStringLiteral("provider")).toString() == QLatin1String("cuda");
    QVariantMap plan{{QStringLiteral("ready"), true},
                     {QStringLiteral("setup"), setup},
                     {QStringLiteral("download"), missing},
                     {QStringLiteral("gpu"), gpu ? QStringLiteral("yes") : QStringLiteral("no")},
                     // Also with an index: it may have been made with --cpu.
                     {QStringLiteral("gpuDownload"), gpu && !status.value(QStringLiteral("gpu_runtime_downloaded")).toBool() ? indexworker::kGpuRuntimeBytes : 0}};
    plan.insert(QStringLiteral("looked"), QVariantMap{{QStringLiteral("images"), status.value(QStringLiteral("indexed")).toInteger()},
                                                      {QStringLiteral("text"), of("text", "read") + of("text", "failed")},
                                                      {QStringLiteral("faces"), of("faces", "read") + of("faces", "failed")}});
    const qint64 forText = of("text", "needs_larger") + of("text", "thumbnail_only");
    const qint64 forFaces = of("faces", "needs_larger") + status.value(QStringLiteral("needs_thumbnail")).toInteger();
    if (!setup) {
        const bool text = m_kind == QLatin1String("text");
        const qint64 needed = text ? forText : forFaces;
        const qint64 fetch = std::min<qint64>(needed, text ? indexworker::kFetchLimit : indexworker::kFetchThumbnailsLimit);
        const qint64 others = of("text", "others"); // not chosen for their text: whatever else there is goes first (#993)
        const bool local = status.value(QStringLiteral("pending")).toInteger() > 0
                           || status.value(QStringLiteral("sharper")).toInteger() > 0
                           || of("text", "waiting") - others > of("text", "needs_larger") || of("text", "larger_here") > 0
                           || of("faces", "waiting") > of("faces", "needs_larger") || of("faces", "crops") > 0
                           || status.value(QStringLiteral("covers_due")).toBool(); // after an update, or a stopped build (#843)
        const bool names = status.value(QStringLiteral("faces"))[QLatin1String("names_due")].toBool();
        plan.insert(QStringLiteral("local"), local || names || others > 0);
        plan.insert(QStringLiteral("onlyLast"), !local && (names || others > 0)); // for AutoIndex once its fetching is done
        plan.insert(QStringLiteral("others"), others > 0);
        if (m_kind != QLatin1String("all")) {
            plan.insert(QStringLiteral("fetch"), fetch);
            plan.insert(QStringLiteral("fetchBytes"), text ? 0 : fetch * indexworker::kThumbnailBytes);
            plan.insert(QStringLiteral("left"), needed - fetch);
        }
    }
    if (m_kind == QLatin1String("all")) {
        plan.insert(QStringLiteral("faces"), forFaces);
        plan.insert(QStringLiteral("text"), forText);
    }
    setPlan(plan);
}

bool IndexJob::start() {
    const int wanted = m_plan.value(QStringLiteral("fetch")).toInt();
    const bool local = m_plan.value(QStringLiteral("local")).toBool();
    const int fetch = m_canDownload() ? wanted : 0;
    m_setup = m_plan.value(QStringLiteral("setup")).toBool();
    if (m_process || !m_mayRun() || !m_plan.value(QStringLiteral("ready")).toBool()
        || !m_plan.value(QStringLiteral("problem")).toString().isEmpty()
        || (!m_setup && fetch == 0 && !local))
        return false;
    m_downloadSkipped = fetch < wanted;
    launch(m_kind, fetch);
    return true;
}

bool IndexJob::startStep(const QString &kind, int fetch, bool gentle, bool onCpu) {
    if (m_process || !m_mayRun() || m_command.isEmpty())
        return false;
    m_setup = m_plan.value(QStringLiteral("setup")).toBool();
    m_downloadSkipped = false;
    launch(kind, fetch, /*step=*/true, gentle, onCpu);
    return true;
}

void IndexJob::launch(const QString &kind, int fetch, bool step, bool gentle, bool onCpu) {
    indexworker::Command command;
    command.program = m_command.first();
    command.arguments = m_command.mid(1) << QStringLiteral("index") << QStringLiteral("--json");
    if (step)
        command.arguments << QStringLiteral("--once");
    if (fetch > 0)
        command.arguments << (kind == QLatin1String("text") ? QStringLiteral("--fetch") : QStringLiteral("--fetch-thumbnails"))
                          << QStringLiteral("--fetch-limit") << QString::number(fetch);
    if (fetch > 0 && step && kind == QLatin1String("text"))
        command.arguments << QStringLiteral("--make-way");
    if (fetch > 0 && step) // AutoIndex names once, when no fetching is left
        command.arguments << QStringLiteral("--no-names");
    if (gentle)
        command.arguments << QStringLiteral("--gentle");
    if (onCpu)
        command.arguments << QStringLiteral("--cpu");
    m_readsOn = m_gaveUpOnGpu = false;
    m_errorCode.clear();
    m_outcome.clear();
    m_left = 0;
    m_failed = m_read = 0;
    m_before = m_others = 0;
    m_looked = m_plan.value(QStringLiteral("looked")).toMap();
    m_stopping = m_wasStopped = m_succeeded = false;
    m_heedsGentle = true;
    m_process = new QProcess(this);
    indexworker::prepare(*m_process, command, /*background=*/true);
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    QProcess::UnixProcessParameters how = m_process->unixProcessParameters();
    how.flags |= QProcess::UnixProcessFlag::UseVFork; // as IndexQuestion::ask
    m_process->setUnixProcessParameters(how);
#endif
    connect(m_process, &QProcess::readyReadStandardOutput, this, &IndexJob::readLines);
    connect(m_process, &QProcess::finished, this, &IndexJob::finished);
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            finished();
    });
    emit logged(QStringLiteral("Looking at photos: chitra %1").arg(command.arguments.mid(m_command.size() - 1).join(QLatin1Char(' '))));
    // uv says nothing about what it downloads.
    setStatus(m_plan.value(QStringLiteral("gpu")).toString() == QLatin1String("unknown")
                  ? tr("Downloading search files…") : tr("Indexing…"));
    m_process->start();
    emit runningChanged();
}

void IndexJob::stop() {
    if (!m_process || std::exchange(m_stopping, true))
        return;
    indexworker::stop(*m_process);
    setStatus(tr("Stopping…"));
}

void IndexJob::readLines() {
    while (m_process && m_process->canReadLine())
        show(QJsonDocument::fromJson(m_process->readLine()).object());
}

void IndexJob::show(const QJsonObject &event) {
    if (const QJsonObject error = event.value(QStringLiteral("error")).toObject(); !error.isEmpty()) {
        m_errorCode = error.value(QStringLiteral("code")).toString();
        emit logged(QStringLiteral("Looking at photos ended: %1").arg(error.value(QStringLiteral("message")).toString()));
        return;
    }
    const QString kind = event.value(QStringLiteral("event")).toString();
    if (kind == QLatin1String("warning")) {
        emit logged(event.value(QStringLiteral("message")).toString());
        m_gaveUpOnGpu |= event.value(QStringLiteral("code")).toString() == QLatin1String("gpu_runtime");
    }
    if (kind == QLatin1String("done"))
        m_readsOn = event.value(QStringLiteral("text"))[QLatin1String("more")].toBool();
    if (kind == QLatin1String("fetch_done")) {
        m_outcome = event.value(QStringLiteral("outcome")).toString();
        m_left = event.value(QStringLiteral("remaining")).toInteger();
        m_failed = int(event.value(QStringLiteral("failed")).toInteger());
        m_read = int(event.value(QStringLiteral("read")).toInteger()
                     + event.value(QStringLiteral("faces_read")).toInteger()
                     + event.value(QStringLiteral("sharpened")).toInteger());
        if (const QString reason = event.value(QStringLiteral("reason")).toString(); !reason.isEmpty())
            emit logged(QStringLiteral("Larger images can't be downloaded: %1").arg(reason));
        if (m_failed > 0)
            emit logged(QStringLiteral("%1 photos could not be downloaded; the first: %2")
                            .arg(m_failed)
                            .arg(event.value(QStringLiteral("failures"))[0][QStringLiteral("reason")].toString()));
    }
    if (m_stopping)
        return;
    if (kind == QLatin1String("download") || kind == QLatin1String("gpu_runtime_download")
        || event.value(QStringLiteral("stage")) == QLatin1String("fetch"))
        m_heedsGentle = false;
    else if (const QString provider = event.value(QStringLiteral("provider")).toString(); !provider.isEmpty())
        m_heedsGentle = provider == QLatin1String("cpu") && event.value(QStringLiteral("stage")) != QLatin1String("names");
    if (kind == QLatin1String("download")) {
        setStatus(tr("Downloading search files: %1 of %2")
                      .arg(sized(event.value(QStringLiteral("done_bytes")).toInteger()),
                           sized(event.value(QStringLiteral("total_bytes")).toInteger())));
    } else if (kind == QLatin1String("gpu_runtime_download")) {
        setStatus(tr("Downloading graphics card support (%1)…").arg(sized(indexworker::kGpuRuntimeBytes)));
    } else if (kind == QLatin1String("start") || kind == QLatin1String("progress")) {
        const QString stage = event.value(QStringLiteral("stage")).toString();
        const QString text = stage == QLatin1String("text")    ? tr("Reading text in photos: %1 of %2")
                             : stage == QLatin1String("faces") ? tr("Finding faces: %1 of %2")
                             : stage == QLatin1String("fetch") ? tr("Downloading photos to index: %1 of %2")
                                                               : tr("Indexing %1 of %2");
        if (stage == QLatin1String("fetch"))
            m_looked.clear(); // what follows is about the downloaded ones
        if (kind == QLatin1String("start") || m_progress.value(QStringLiteral("phase")).toString() != stage) {
            // Photos looked at again, in a larger image, were counted already; alone, only they are what this step does.
            const qint64 again = event.value(QStringLiteral("again")).toInteger(), total = event.value(QStringLiteral("total")).toInteger();
            m_others = std::max<qint64>(0, m_looked.value(stage).toLongLong() - again);
            m_before = again > 0 && again == total ? 0 : m_others;
        }
        // A build reads text in two stages, and can leave most of the second to the next build (#993): each goes on from
        // what was read, not from what there was to read.
        m_looked[stage] = m_others + event.value(QStringLiteral("done")).toInteger();
        // Of the whole library: a run that goes on where another was stopped doesn't seem to start over.
        const qint64 before = m_before;
        const auto number = [&](const char *name) { return QLocale().toString(before + event.value(QLatin1String(name)).toInteger()); };
        m_progress = {{QStringLiteral("phase"), stage},
                      {QStringLiteral("done"), before + event.value(QStringLiteral("done")).toInteger()},
                      {QStringLiteral("total"), before + event.value(QStringLiteral("total")).toInteger()}};
        const double rate = event.value(QStringLiteral("rate")).toDouble();
        setStatus(text.arg(number("done"), number("total")),
                  rate > 0 ? (event.value(QStringLiteral("total")).toDouble() - event.value(QStringLiteral("done")).toDouble()) / rate
                           : -1);
    }
}

void IndexJob::setStatus(const QString &text, double secondsLeft) {
    m_statusText = text;
    const int minutes = int(std::ceil(secondsLeft / 60));
    m_timeLeft = secondsLeft <= 0 ? QString()
                 : minutes < 60   ? tr("About %Ln minutes left in this step", nullptr, minutes)
                                  : tr("About %Ln hours left in this step", nullptr, qRound(minutes / 60.0));
    emit statusChanged();
}

void IndexJob::finished() {
    readLines();
    QProcess *process = std::exchange(m_process, nullptr);
    if (!process)
        return;
    process->deleteLater();
    const bool ok = process->error() != QProcess::FailedToStart && process->exitStatus() == QProcess::NormalExit
        && process->exitCode() == 0;
    const bool stopped = std::exchange(m_stopping, false);
    m_succeeded = ok;
    m_wasStopped = stopped; // also when it was done before it noticed
    m_statusText.clear();
    m_progress = {};
    m_timeLeft.clear();
    emit statusChanged();
    emit runningChanged();
    if (const auto then = std::exchange(m_then, nullptr)) {
        emit abandoned();
        then();
        return;
    }

    if (stopped) {
        emit ended(tr("Stopped. Your progress is saved."), false);
        return;
    }
    if (ok) {
        if (m_downloadSkipped || m_outcome == QLatin1String("offline")) // the first as the sheet said: no failure
            emit ended(tr("The photos on this computer are indexed. The rest need iCloud, which is offline or signed out."), !m_downloadSkipped);
        else if (m_outcome == QLatin1String("timed_out") || isNotShareable())
            emit ended(tr("The photos on this computer are indexed, but more couldn’t be downloaded."), true);
        else if (m_failed > 0)
            emit ended(tr("Done, but %Ln photos couldn’t be downloaded. You can try again later.", nullptr, m_failed), false);
        else if (m_left > 0)
            emit ended(tr("Done. %Ln photos are left for another time.", nullptr, int(m_left)), false);
        else
            emit ended(m_setup ? tr("Search is ready") : tr("Finished indexing"), false);
        return;
    }
    if (m_errorCode.isEmpty())
        emit logged(QStringLiteral("Looking at photos failed: %1")
                        .arg(process->error() == QProcess::FailedToStart
                                 ? process->errorString()
                                 : QString::fromUtf8(process->readAllStandardError()).trimmed().right(2000)));
    emit ended(m_errorCode == QLatin1String("locked")            ? tr("Indexing is running in a terminal")
               : m_errorCode == QLatin1String("download_failed") ? tr("Couldn’t download search files. Check your connection and try again.")
                                                                 : tr("Couldn’t index your photos. See Diagnostics for details."),
               true);
}

} // namespace chitra
