#include "readerjob.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcess>
#include <QSettings>
#include <QThread>

#include <utility>

#include <sys/file.h>

#include "autoindex.h"
#include "buildinfo.h"

namespace chitra {

namespace {

constexpr int kGoneMs = 3000; // a killed process, at most
constexpr int kEndMs = 30000; // the same where nobody waits: one that hangs in the driver may never go
// The build whose `reader get` failed for good on this graphics card.
const QString kBrokenKey = QStringLiteral("search/check_broken");

QString settingsPath(const QString &dataDir) { return QDir(dataDir).filePath(QStringLiteral("settings.ini")); }

// A `reader get` holds this until it is gone, also one that was killed, and could still write until then. Why it isn't ours
// after a while, or "".
QString takeLock(const QString &dataDir, QFile *lock) {
    lock->setFileName(QDir(dataDir).filePath(QStringLiteral("reader.lock")));
    if (!lock->open(QIODevice::ReadWrite))
        return lock->errorString();
    for (int waited = 0; flock(lock->handle(), LOCK_EX | LOCK_NB) != 0; waited += 10) {
        if (waited >= kGoneMs) // one of a terminal, which goes on
            return QStringLiteral("another program is getting it ready");
        QThread::msleep(10);
    }
    return {};
}

// All there is of the model (the worker's Reader.name), and nothing else. Why it couldn't be, or "".
QString removeFolder(const QString &dataDir) {
    const QString path = QDir(dataDir).filePath(QStringLiteral("models/qwen3-vl-reranker-2b"));
    const QFileInfo folder(path);
    if (!folder.exists() && !folder.isSymLink())
        return {};
    QFile lock;
    if (const QString problem = takeLock(dataDir, &lock); !problem.isEmpty())
        return problem;
    // Of a link only the link: removeRecursively() would empty the folder it points to, which is the user's.
    const bool removed = folder.isSymLink() ? QFile::remove(path) : QDir(path).removeRecursively();
    return removed ? QString() : QStringLiteral("some of its files are still there");
}

} // namespace

ReaderJob::ReaderJob(const IndexQuestion::Paths &paths, BackendOptions::Reader may, const QString &powerSupplies, bool compatible,
                     QObject *parent)
    : QObject(parent), m_paths(paths), m_may(may), m_powerSupplies(powerSupplies), m_compatible(compatible && !paths.sampleLibrary) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
    m_deadline.setSingleShot(true);
    m_deadline.setInterval(kAnswerWait);
    connect(&m_deadline, &QTimer::timeout, this, [this] {
        m_question.kill();
        noAnswer(IndexProblem::Failed, QStringLiteral("no answer after %1 s").arg(m_deadline.interval() / 1000));
    });
    connect(&m_question, &IndexQuestion::answered, this,
            [this](const QByteArray &json) { takeStatus(QJsonDocument::fromJson(json).object()); });
    connect(&m_question, &IndexQuestion::failed, this, &ReaderJob::noAnswer);
    m_silence.setSingleShot(true);
    m_silence.setInterval(kSilence);
    connect(&m_silence, &QTimer::timeout, this, [this] {
        emit logged(QStringLiteral("Getting the model that checks photos ready failed: nothing heard for %1 s").arg(m_silence.interval() / 1000));
        endRun();
        setState(State::Broken);
    });
    if (paths.sampleLibrary)
        m_state = State::SampleLibrary;
}

ReaderJob::~ReaderJob() {
    m_question.kill();
    endRun(); // nothing is lost: the next run goes on with what is there
    if (m_ending && !m_ending->waitForFinished(kGoneMs))
        m_ended->release();
    m_pool.waitForDone();
}

// Kills the run. What the pool does from now on comes after its end: until then it may still be about to take the lock and
// to write. False: there was none.
bool ReaderJob::endRun() {
    m_silence.stop();
    QProcess *process = std::exchange(m_process, nullptr);
    if (!process)
        return false;
    process->disconnect(this);
    process->setParent(QCoreApplication::instance());
    m_ending = process;
    m_ended = std::make_shared<QSemaphore>();
    connect(process, &QProcess::stateChanged, process, [process, ended = m_ended](QProcess::ProcessState state) {
        if (state == QProcess::NotRunning) { // also when it couldn't start
            ended->release();
            process->deleteLater();
        }
    });
    indexworker::kill(*process);
    m_pool.start([ended = m_ended] { ended->tryAcquire(1, kEndMs); });
    return true;
}

QString ReaderJob::statusText() const {
    switch (m_state) {
    case State::Unknown: return m_on && m_asking ? tr("Preparing…") : QString();
    case State::SampleLibrary: return tr("The sample library can’t be searched by content");
    case State::NoUv: return tr("Needs uv, a free tool that isn’t installed yet.");
    case State::NoSoftware: return tr("Available once your photos are indexed.");
    case State::NoGpu: return tr("Needs an NVIDIA graphics card.");
    case State::OldDriver: return tr("Needs NVIDIA driver 580 or newer.");
    case State::OldGpu: return tr("Needs a newer NVIDIA graphics card.");
    case State::GpuMemory: return tr("Needs a graphics card with more memory.");
    case State::Usable: return m_on ? tr("Preparing…") : QString(); // it is being asked about
    case State::Downloading:
        return m_total > 0 ? tr("Downloading… %1 of %2").arg(indexworker::sized(m_done), indexworker::sized(m_total)) : tr("Downloading…");
    case State::Preparing: return tr("Preparing…");
    case State::Ready: return tr("Ready");
    case State::DownloadFailed: return tr("Couldn’t download. Chitra tries again the next time it starts.");
    case State::NoSpace:
        return m_needed > 0 ? tr("Not enough disk space: needs %1 free.").arg(indexworker::sized(m_needed)) : tr("Not enough disk space.");
    case State::GpuBusy: return tr("The graphics card is busy. Chitra tries again the next time it starts.");
    case State::LowBattery: return tr("The battery is low. Chitra tries again the next time it starts.");
    case State::Stopped: return tr("Checking stopped after it failed twice.");
    case State::BrokenGpu: return tr("Couldn’t set up checking on this graphics card. See Diagnostics.");
    case State::Broken: break;
    }
    return tr("Couldn’t set up checking. See Diagnostics.");
}

void ReaderJob::setCompatible(bool compatible) {
    if (m_compatible == compatible)
        return;
    m_compatible = compatible;
    emit compatibleChanged();
}

void ReaderJob::setState(State state, qint64 done, qint64 total) {
    const bool wasReady = isReady(), hadFailed = hasFailed();
    m_state = state;
    m_done = done;
    m_total = total;
    if (QString text = statusText(); text != m_shown || hasFailed() != hadFailed) {
        m_shown = std::move(text);
        emit changed();
    }
    if (isReady() != wasReady)
        emit readyChanged();
}

void ReaderJob::setOn(bool on, bool atStart) {
    if (on && m_on)
        return;
    const bool wasReady = isReady();
    m_on = on;
    if (on) {
        if (hasFailed())
            m_state = State::Unknown;
        ask(/*background=*/true, atStart);
        return;
    }
    ++m_generation;
    m_asking = false;
    m_after = After::Nothing;
    m_deadline.stop();
    m_question.kill();
    const bool killed = endRun();
    setState(std::min(m_state, State::Usable));
    if (wasReady)
        emit readyChanged(); // ends the checker, which has the files open
    m_pool.start([dataDir = m_paths.dataDir, killed] {
        QSettings(settingsPath(dataDir), QSettings::IniFormat).remove(kBrokenKey);
        if (QFile lock; killed)
            takeLock(dataDir, &lock); // so that the next run finds it free
    });
}

void ReaderJob::removeModel() {
    if (m_paths.sampleLibrary)
        return;
    m_pool.start([this, dataDir = m_paths.dataDir] {
        const QString problem = removeFolder(dataDir);
        QMetaObject::invokeMethod(this, [this, problem] {
            if (!problem.isEmpty())
                emit logged(QStringLiteral("Couldn't remove the model that checks photos: %1").arg(problem));
        }, Qt::QueuedConnection);
    });
}

void ReaderJob::look() {
    // Downloading without a process: another one is at it, and may be done.
    if (!m_process && !m_asking && !(m_on && m_state > State::Downloading))
        ask(/*background=*/false);
}

void ReaderJob::retry() {
    if (!hasFailed())
        return;
    if (m_state == State::Stopped) {
        setState(State::Ready); // which has it checked from the start again
        return;
    }
    m_state = State::Unknown;
    m_pool.start([dataDir = m_paths.dataDir] { QSettings(settingsPath(dataDir), QSettings::IniFormat).remove(kBrokenKey); });
    ask(/*background=*/false);
}

void ReaderJob::checkingStopped() {
    if (!isReady())
        return;
    m_after = After::ChecksFailed;
    setState(State::Usable);
    ask(/*background=*/true);
}

void ReaderJob::indexChanged() {
    if (m_asking)
        m_indexChanged = true; // the answer may be of before
    else if (m_state == State::NoSoftware)
        ask(/*background=*/true);
}

void ReaderJob::ask(bool background, bool atStart) {
    if (m_paths.sampleLibrary || m_may == BackendOptions::Reader::Never)
        return;
    m_asking = true;
    m_indexChanged = false;
    const int generation = ++m_generation;
    m_deadline.stop();
    m_question.kill();
    setState(m_state); // the line
    m_pool.start([this, generation, background, paths = m_paths, powerSupplies = atStart ? m_powerSupplies : QString()] {
        const auto command = [&](const QStringList &arguments, bool offline) {
            return indexworker::command(QStringList{QStringLiteral("reader")} << arguments, paths.dataDir, paths.cacheDir, offline);
        };
        const auto status = command({QStringLiteral("status"), QStringLiteral("--json")}, /*offline=*/true);
        const auto get = command({QStringLiteral("get"), QStringLiteral("--json-progress")}, /*offline=*/false);
        const bool broke = QSettings(settingsPath(paths.dataDir), QSettings::IniFormat).value(kBrokenKey).toString() == buildVersion();
        const bool hasIndex = indexworker::hasIndex(paths.dataDir);
        const bool batteryLow = !powerSupplies.isEmpty() && AutoIndex::power(powerSupplies) == AutoIndex::Power::Low;
        QMetaObject::invokeMethod(this, [this, generation, background, status, get, broke, hasIndex, batteryLow] {
            if (generation != m_generation)
                return;
            m_get = get;
            m_brokeBefore = broke;
            m_hasIndex = hasIndex;
            m_batteryLow = batteryLow;
            using Problem = indexworker::Command::Problem;
            if (status.problem == Problem::None) {
                m_deadline.start();
                m_question.ask(status, background);
                return;
            }
            noAnswer(status.problem == Problem::NoUv ? IndexProblem::NoUv : IndexProblem::Failed, QStringLiteral("could not find chitra_index.py"));
        }, Qt::QueuedConnection);
    });
}

void ReaderJob::noAnswer(IndexProblem problem, const QString &detail) {
    m_deadline.stop();
    m_asking = false;
    const After after = std::exchange(m_after, After::Nothing);
    if (problem == IndexProblem::NoUv) {
        setCompatible(false);
        setState(State::NoUv);
    } else if (problem != IndexProblem::NoRuntime) {
        emit logged(QStringLiteral("Asking about the model that checks photos failed: %1").arg(detail));
        setState(State::Broken);
    } else if (!m_hasIndex) {
        setCompatible(false);
        setState(State::NoSoftware); // it comes with the index
        if (m_indexChanged)
            ask(/*background=*/true);
    } else { // uv's cache was cleaned. `reader get` isn't offline: it brings that back, and says what else is wrong
        m_missing = 0;
        m_software = false;
        goOn(/*ready=*/false, after);
    }
}

void ReaderJob::takeStatus(const QJsonObject &status) {
    m_deadline.stop();
    m_asking = false;
    const After after = std::exchange(m_after, After::Nothing);
    setCompatible(status.value(QStringLiteral("usable")).toBool());
    if (!m_compatible) {
        const QString reason = status.value(QStringLiteral("reason")).toString();
        setState(reason == QLatin1String("old_driver")   ? State::OldDriver
                 : reason == QLatin1String("old_gpu")    ? State::OldGpu
                 : reason == QLatin1String("gpu_memory") ? State::GpuMemory
                                                         : State::NoGpu);
        return;
    }
    m_missing = status.value(QStringLiteral("missing_bytes")).toInteger();
    // uv's cache may have been cleaned since.
    m_software = status.value(QStringLiteral("runtime_downloaded")).toBool();
    goOn(status.value(QStringLiteral("ready")).toBool() && m_software, after);
}

// It can be used, as far as is known.
void ReaderJob::goOn(bool ready, After after) {
    if (!m_on) {
        setState(State::Usable);
    } else if (after == After::GpuFailed) { // it was tried a moment ago
        setState(State::BrokenGpu);
    } else if (ready) {
        setState(after == After::ChecksFailed ? State::Stopped : State::Ready);
    } else if (m_brokeBefore) {
        setState(State::BrokenGpu);
    } else if (m_may != BackendOptions::Reader::Get) {
        setState(State::DownloadFailed);
    } else if (m_batteryLow) {
        setState(State::LowBattery);
    } else {
        setState(m_missing > 0 || !m_software ? State::Downloading : State::Preparing);
        get();
    }
}

void ReaderJob::get() {
    m_errorCode.clear();
    m_errorText.clear();
    m_needed = 0;
    m_process = new QProcess(this);
    indexworker::prepare(*m_process, m_get, /*background=*/true);
    connect(m_process, &QProcess::readyReadStandardOutput, this, &ReaderJob::readLines);
    connect(m_process, &QProcess::finished, this, &ReaderJob::finished);
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            finished();
    });
    emit logged(QStringLiteral("Getting the model that checks photos ready: %1 MB to download").arg(m_missing / 1'000'000));
    m_began.start();
    if (m_software) // else uv downloads first, and says nothing of it
        m_silence.start();
    m_process->start();
}

void ReaderJob::readLines() {
    while (m_process && m_process->canReadLine()) {
        const QJsonObject event = QJsonDocument::fromJson(m_process->readLine()).object();
        if (event.value(QStringLiteral("event")).toString() == QLatin1String("gpu_runtime_download"))
            m_silence.stop(); // up to 2.4 GB without a line. uv gives up by itself when nothing comes
        else
            m_silence.start();
        show(event);
    }
}

void ReaderJob::show(const QJsonObject &event) {
    if (const QJsonObject error = event.value(QStringLiteral("error")).toObject(); !error.isEmpty()) {
        m_errorCode = error.value(QStringLiteral("code")).toString();
        m_errorText = error.value(QStringLiteral("message")).toString();
        m_needed = error.value(QStringLiteral("needed_bytes")).toInteger();
        return;
    }
    const QString kind = event.value(QStringLiteral("event")).toString();
    if (kind == QLatin1String("gpu_runtime_download")) // how much isn't said: 15 MB, or 2.4 GB without the index's
        setState(State::Downloading);
    else if (kind == QLatin1String("download"))
        setState(State::Downloading, event.value(QStringLiteral("done_bytes")).toInteger(), event.value(QStringLiteral("total_bytes")).toInteger());
    else if (kind == QLatin1String("start") || kind == QLatin1String("progress"))
        setState(State::Preparing);
}

void ReaderJob::finished() {
    readLines();
    QProcess *process = std::exchange(m_process, nullptr);
    if (!process)
        return;
    m_silence.stop();
    process->deleteLater();
    const bool ran = process->error() != QProcess::FailedToStart && process->exitStatus() == QProcess::NormalExit;
    if (ran && process->exitCode() == 0) {
        emit logged(QStringLiteral("The model that checks photos is ready after %1 s").arg(m_began.elapsed() / 1000));
        setState(State::Ready);
        return;
    }
    // uv exits with 1 or 2 when it can't start the worker: what it runs on couldn't be downloaded.
    if (m_errorCode.isEmpty() && ran && (process->exitCode() == 1 || process->exitCode() == 2))
        m_errorCode = QStringLiteral("download_failed");
    if (m_errorText.isEmpty())
        m_errorText = process->error() == QProcess::FailedToStart ? process->errorString()
                                                                  : QString::fromUtf8(process->readAllStandardError()).trimmed().right(2000);
    emit logged(QStringLiteral("Getting the model that checks photos ready failed after %1 s: %2 (%3)")
                    .arg(m_began.elapsed() / 1000).arg(m_errorText, m_errorCode));
    if (m_errorCode == QLatin1String("locked")) {
        setState(State::Downloading); // by another process: look() asks again
    } else if (m_errorCode == QLatin1String("download_failed")) {
        setState(State::DownloadFailed);
    } else if (m_errorCode == QLatin1String("no_space")) {
        setState(State::NoSpace);
    } else if (m_errorCode == QLatin1String("gpu_busy")) {
        setState(State::GpuBusy);
    } else if (m_errorCode == QLatin1String("gpu_unavailable")) { // there may be none, if `status` couldn't be asked before
        m_after = After::GpuFailed;
        setState(State::Usable);
        ask(/*background=*/true);
    } else if (m_errorCode == QLatin1String("self_check_failed")) {
        setState(State::BrokenGpu);
        // It comes again each time, until something is updated.
        m_pool.start([path = settingsPath(m_paths.dataDir)] {
            QSettings(path, QSettings::IniFormat).setValue(kBrokenKey, buildVersion());
        });
    } else {
        setState(State::Broken);
    }
}

} // namespace chitra
