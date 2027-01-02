#include "workerhelper.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>

#include <algorithm>

#include "indexreader.h"

namespace chitra {

namespace {
constexpr int kReapMs = 1000; // a killed process is gone in milliseconds
constexpr qsizetype kRemembered = 32; // 2 KB each, and
constexpr qsizetype kLongest = 1000; // characters: an agent may send any number of them, of which the model reads 64 tokens
constexpr QLatin1String kText("text"), kPhotos("photos"); // of a request
}

WorkerHelper::WorkerHelper(QObject *parent, std::chrono::milliseconds deadline, std::chrono::milliseconds mostIdle) : QObject(parent) {
    m_deadline.setSingleShot(true);
    m_deadline.setInterval(deadline);
    connect(&m_deadline, &QTimer::timeout, this, [this] {
        broken(IndexProblem::Failed, QStringLiteral("the image index worker doesn't answer"), /*hung=*/true);
    });
    m_idle.setSingleShot(true);
    m_idle.setInterval(mostIdle);
    connect(&m_idle, &QTimer::timeout, this, &WorkerHelper::discard);
}

// A helper let go of just before counts too. Left running, Qt would warn as it destroys the QProcess.
WorkerHelper::~WorkerHelper() {
    discard();
    for (QProcess *process : findChildren<QProcess *>(Qt::FindDirectChildrenOnly))
        process->waitForFinished(kReapMs); // false at once for one that is gone
}

void WorkerHelper::askFor(const QJsonObject &request, const indexworker::Command &command) {
    const auto known = std::find_if(m_recent.begin(), m_recent.end(), [&](const auto &one) { return one.first == request; });
    if (known != m_recent.end()) {
        m_wanted.reset();
        m_recent.move(known - m_recent.begin(), 0);
        emit answered(QByteArray(m_recent.first().second));
        return;
    }
    m_wanted = request;
    m_command = command;
    if (!m_process)
        start();
    send();
}

void WorkerHelper::startEarly(const indexworker::Command &command) {
    if (m_process)
        return;
    m_command = command;
    start();
    send();
}

void WorkerHelper::end() {
    stop();
    discard();
}

void WorkerHelper::start() {
    m_proven = false;
    m_process = new QProcess(this);
    indexworker::prepare(*m_process, m_command);
    m_process->setStandardInputFile({}); // a pipe: when it closes, the helper ends
    connect(m_process, &QProcess::readyReadStandardOutput, this, &WorkerHelper::read);
    connect(m_process, &QProcess::finished, this, &WorkerHelper::ended);
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) // else finished() follows
            broken(IndexProblem::Failed, m_process->errorString());
    });
    m_process->start();
}

void WorkerHelper::send() {
    if (!m_process || m_sent)
        return;
    if (!m_wanted) {
        m_idle.start();
        return;
    }
    m_idle.stop();
    m_outdated = false;
    m_sent = m_wanted;
    m_process->write(QJsonDocument(*m_sent).toJson(QJsonDocument::Compact) + '\n');
    m_deadline.start();
}

void WorkerHelper::read() {
    while (m_process && m_process->canReadLine()) {
        const QByteArray line = m_process->readLine();
        IndexProblem problem = IndexProblem::Failed;
        QString detail;
        if (const QJsonObject error = QJsonDocument::fromJson(line).object().value(QStringLiteral("error")).toObject(); !error.isEmpty()) {
            const bool unasked = !m_wanted;
            problem = indexProblemOf(error.value(QStringLiteral("code")).toString());
            detail = error.value(QStringLiteral("message")).toString();
            broken(problem, detail);
            if (unasked)
                emit failedUnasked(problem, detail);
        } else if (!m_sent) {
            broken(IndexProblem::Failed, QStringLiteral("the image index worker said something without being asked"));
        } else if (!isAnswer(*m_sent, line, &problem, &detail)) { // before it is remembered
            broken(problem, detail);
        } else {
            m_deadline.stop();
            m_proven = true;
            const QJsonObject request = *std::exchange(m_sent, std::nullopt);
            if (request.value(kText).toString().size() <= kLongest && !m_outdated && lasts(line)) {
                m_recent.prepend({request, line});
                m_recent.resize(std::min(m_recent.size(), kRemembered));
            }
            if (m_wanted == request) {
                m_wanted.reset();
                emit answered(line);
            }
            send();
        }
    }
}

void WorkerHelper::ended() {
    // uv exits with 1 or 2 when it can't start the script: offline, for want of the runtime.
    const bool uv = !m_proven && m_process->exitStatus() == QProcess::NormalExit && (m_process->exitCode() == 1 || m_process->exitCode() == 2);
    const QString said = QString::fromUtf8(m_process->readAllStandardError()).trimmed().section(QLatin1Char('\n'), -1);
    broken(uv ? IndexProblem::NoRuntime : IndexProblem::Failed,
           said.isEmpty() ? QStringLiteral("the image index worker ended without an answer") : said);
}

// The helper is of no more use. Another one gets what this one wasn't asked, or, as it had worked before,
// couldn't answer: it may have ended for want of questions just then.
void WorkerHelper::broken(IndexProblem problem, const QString &detail, bool hung) {
    const bool again = m_wanted && m_sent && (*m_wanted != *m_sent || (m_proven && !hung));
    discard();
    if (again) {
        start();
        send();
    } else if (m_wanted) {
        m_wanted.reset();
        emit failed(problem, detail);
    }
}

void WorkerHelper::discard() {
    m_deadline.stop();
    m_idle.stop();
    m_sent.reset();
    if (QProcess *process = std::exchange(m_process, nullptr)) {
        process->disconnect(this);
        connect(process, &QProcess::finished, process, &QObject::deleteLater);
        if (process->state() == QProcess::NotRunning)
            process->deleteLater();
        else
            indexworker::kill(*process);
    }
}

QStringList DescriptionHelper::arguments() {
    return {QStringLiteral("embed"), QStringLiteral("--serve"), QStringLiteral("--json")};
}

void DescriptionHelper::ask(const QString &description, const indexworker::Command &command) {
    askFor({{kText, description}}, command);
}

bool DescriptionHelper::isAnswer(const QJsonObject &, const QByteArray &line, IndexProblem *problem, QString *detail) const {
    IndexReader reader{QString()};
    QByteArray vector;
    if (reader.describedVector(line, &vector))
        return true;
    *problem = indexProblemOf(reader.failure().code);
    *detail = reader.failure().message;
    return false;
}

QStringList CheckHelper::arguments() {
    return {QStringLiteral("check"), QStringLiteral("--serve"), QStringLiteral("--json")};
}

QList<Likely> CheckHelper::likely(const QByteArray &json) {
    QList<Likely> out;
    for (const QJsonValue &p : QJsonDocument::fromJson(json).object().value(QStringLiteral("p")).toArray()) {
        if (!p.isDouble() && !p.isNull())
            return {};
        out << (p.isNull() ? Likely() : p.toDouble());
    }
    return out;
}

void CheckHelper::ask(const QString &text, const QStringList &photos, const indexworker::Command &command) {
    askFor({{kText, text}, {kPhotos, QJsonArray::fromStringList(photos)}}, command);
}

bool CheckHelper::isAnswer(const QJsonObject &request, const QByteArray &line, IndexProblem *problem, QString *detail) const {
    if (likely(line).size() == request.value(kPhotos).toArray().size())
        return true;
    *problem = IndexProblem::Failed;
    *detail = QStringLiteral("the image index worker gave no answer for these photos");
    return false;
}

bool CheckHelper::lasts(const QByteArray &line) const {
    return !likely(line).contains(Likely());
}

} // namespace chitra
