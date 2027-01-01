#include "indexquestion.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>

#include <utility>

namespace chitra {

IndexProblem indexProblemOf(const QString &code) {
    if (code == QLatin1String("index_missing") || code == QLatin1String("model_missing"))
        return IndexProblem::NoIndex;
    if (code == QLatin1String("index_mismatch"))
        return IndexProblem::OtherVersion;
    if (code == QLatin1String("ocr_missing"))
        return IndexProblem::NoText;
    if (code == QLatin1String("faces_missing") || code == QLatin1String("face_crops_unread"))
        return IndexProblem::NoFaces;
    if (code == QLatin1String("no_face_crops"))
        return IndexProblem::NoPicture;
    if (code == QLatin1String("not_indexed"))
        return IndexProblem::NotIndexed;
    if (code == QLatin1String("unknown_person")) // renamed since the name was read: nobody matches
        return IndexProblem::None;
    if (code == QLatin1String("checker_missing"))
        return IndexProblem::NoChecker;
    if (code == QLatin1String("gpu_busy"))
        return IndexProblem::GpuBusy;
    return IndexProblem::Failed;
}

QString indexProblemKey(IndexProblem problem) {
    switch (problem) {
    case IndexProblem::None: return {};
    case IndexProblem::NoIndex: return QStringLiteral("no-index");
    case IndexProblem::OtherVersion: return QStringLiteral("other-version");
    case IndexProblem::NoText: return QStringLiteral("no-text");
    case IndexProblem::NoFaces: return QStringLiteral("no-faces");
    case IndexProblem::NoPicture: return QStringLiteral("no-picture");
    case IndexProblem::NotIndexed: return QStringLiteral("not-indexed");
    case IndexProblem::NoUv: return QStringLiteral("no-uv");
    case IndexProblem::NoRuntime: return QStringLiteral("no-runtime");
    case IndexProblem::SampleLibrary: return QStringLiteral("sample-library");
    case IndexProblem::NoChecker: // the window has nothing to say of these
    case IndexProblem::GpuBusy:
    case IndexProblem::Failed: break;
    }
    return QStringLiteral("failed");
}

IndexQuestion::Prepared IndexQuestion::prepare(const QStringList &arguments, const Paths &paths) {
    Prepared out;
    if (paths.sampleLibrary) {
        out.problem = IndexProblem::SampleLibrary;
    } else if (!indexworker::hasIndex(paths.dataDir)) {
        out.problem = IndexProblem::NoIndex;
    } else {
        out.command = indexworker::command(arguments, paths.dataDir, paths.cacheDir, /*offline=*/true);
        if (out.command.problem == indexworker::Command::Problem::NoUv) {
            out.problem = IndexProblem::NoUv;
        } else if (out.command.problem != indexworker::Command::Problem::None) {
            out.problem = IndexProblem::Failed;
            out.error = QStringLiteral("could not find chitra_index.py");
        }
    }
    return out;
}

void IndexQuestion::ask(const indexworker::Command &command, bool background) {
    stop();
    m_worker = new QProcess(this);
    indexworker::prepare(*m_worker, command, background);
    connect(m_worker, &QProcess::finished, this, &IndexQuestion::finished);
    connect(m_worker, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return; // finished() follows
        QProcess *worker = std::exchange(m_worker, nullptr);
        worker->deleteLater();
        emit failed(IndexProblem::Failed, worker->errorString());
    });
    m_worker->start();
}

QProcess *IndexQuestion::letGo() {
    QProcess *worker = std::exchange(m_worker, nullptr);
    if (worker) { // nobody waits for it
        worker->disconnect(this);
        worker->setParent(QCoreApplication::instance());
        connect(worker, &QProcess::finished, worker, &QObject::deleteLater);
    }
    return worker;
}

void IndexQuestion::stop() {
    if (QProcess *worker = letGo())
        indexworker::stop(*worker); // SIGTERM, which uv passes on. SIGKILL for uv alone would leave the worker behind.
}

void IndexQuestion::kill() {
    if (QProcess *worker = letGo())
        indexworker::kill(*worker);
}

void IndexQuestion::finished() {
    QProcess *worker = std::exchange(m_worker, nullptr);
    worker->deleteLater();
    const QByteArray output = worker->readAllStandardOutput();
    if (worker->exitStatus() == QProcess::NormalExit && worker->exitCode() == 0) {
        emit answered(output);
        return;
    }
    const QJsonObject failure = QJsonDocument::fromJson(output).object().value(QStringLiteral("error")).toObject();
    if (!failure.isEmpty()) {
        emit failed(indexProblemOf(failure.value(QStringLiteral("code")).toString()), failure.value(QStringLiteral("message")).toString());
        return;
    }
    // uv exits with 1 or 2 when it can't start the script: offline, for want of the runtime.
    const bool uv = worker->exitStatus() == QProcess::NormalExit && (worker->exitCode() == 1 || worker->exitCode() == 2);
    emit failed(uv ? IndexProblem::NoRuntime : IndexProblem::Failed,
                QString::fromUtf8(worker->readAllStandardError()).trimmed().section(QLatin1Char('\n'), -1));
}

} // namespace chitra
