#include "descriptionhelper.h"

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
}

QStringList DescriptionHelper::arguments() {
    return {QStringLiteral("embed"), QStringLiteral("--serve"), QStringLiteral("--json")};
}

DescriptionHelper::DescriptionHelper(QObject *parent, std::chrono::milliseconds deadline) : QObject(parent) {
    m_deadline.setSingleShot(true);
    m_deadline.setInterval(deadline);
    connect(&m_deadline, &QTimer::timeout, this, [this] {
        broken(IndexProblem::Failed, QStringLiteral("the image index worker doesn't answer"), /*hung=*/true);
    });
}

// A helper let go of just before counts too. Left running, Qt would warn as it destroys the QProcess.
DescriptionHelper::~DescriptionHelper() {
    discard();
    for (QProcess *process : findChildren<QProcess *>(Qt::FindDirectChildrenOnly))
        process->waitForFinished(kReapMs); // false at once for one that is gone
}

void DescriptionHelper::ask(const QString &description, const indexworker::Command &command) {
    const auto known = std::find_if(m_recent.begin(), m_recent.end(), [&](const auto &one) { return one.first == description; });
    if (known != m_recent.end()) {
        m_wanted.reset();
        m_recent.move(known - m_recent.begin(), 0);
        emit answered(QByteArray(m_recent.first().second));
        return;
    }
    m_wanted = description;
    m_command = command;
    if (!m_process)
        start();
    send();
}

void DescriptionHelper::start() {
    m_proven = false;
    m_process = new QProcess(this);
    indexworker::prepare(*m_process, m_command);
    m_process->setStandardInputFile({}); // a pipe: when it closes, the helper ends
    connect(m_process, &QProcess::readyReadStandardOutput, this, &DescriptionHelper::read);
    connect(m_process, &QProcess::finished, this, &DescriptionHelper::ended);
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) // else finished() follows
            broken(IndexProblem::Failed, m_process->errorString());
    });
    m_process->start();
}

void DescriptionHelper::send() {
    if (!m_process || m_sent || !m_wanted)
        return;
    m_sent = m_wanted;
    m_process->write(QJsonDocument(QJsonObject{{QStringLiteral("text"), *m_sent}}).toJson(QJsonDocument::Compact) + '\n');
    m_deadline.start();
}

void DescriptionHelper::read() {
    while (m_process && m_process->canReadLine()) {
        const QByteArray line = m_process->readLine();
        IndexReader reader{QString()};
        QByteArray vector;
        if (const QJsonObject error = QJsonDocument::fromJson(line).object().value(QStringLiteral("error")).toObject(); !error.isEmpty()) {
            broken(indexProblemOf(error.value(QStringLiteral("code")).toString()), error.value(QStringLiteral("message")).toString());
        } else if (!m_sent) {
            broken(IndexProblem::Failed, QStringLiteral("the image index worker said something without being asked"));
        } else if (!reader.describedVector(line, &vector)) { // before it is remembered
            broken(indexProblemOf(reader.failure().code), reader.failure().message);
        } else {
            m_deadline.stop();
            m_proven = true;
            const QString description = *std::exchange(m_sent, std::nullopt);
            if (description.size() <= kLongest) {
                m_recent.prepend({description, line});
                m_recent.resize(std::min(m_recent.size(), kRemembered));
            }
            if (m_wanted == description) {
                m_wanted.reset();
                emit answered(line);
            }
            send();
        }
    }
}

void DescriptionHelper::ended() {
    // uv exits with 1 or 2 when it can't start the script: offline, for want of the runtime.
    const bool uv = !m_proven && m_process->exitStatus() == QProcess::NormalExit && (m_process->exitCode() == 1 || m_process->exitCode() == 2);
    const QString said = QString::fromUtf8(m_process->readAllStandardError()).trimmed().section(QLatin1Char('\n'), -1);
    broken(uv ? IndexProblem::NoRuntime : IndexProblem::Failed,
           said.isEmpty() ? QStringLiteral("the image index worker ended without an answer") : said);
}

// The helper is of no more use. Another one gets what this one wasn't asked, or, as it had worked before,
// couldn't answer: it may have ended for want of descriptions just then.
void DescriptionHelper::broken(IndexProblem problem, const QString &detail, bool hung) {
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

void DescriptionHelper::discard() {
    m_deadline.stop();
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

} // namespace chitra
