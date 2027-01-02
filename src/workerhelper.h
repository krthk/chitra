// Keeps one image index worker for the next questions (docs/arch/image-index.md): DescriptionHelper, which turns
// descriptions into the vectors photos are ranked by, and CheckHelper, which asks the reader whether photos answer a
// question. The worker is started by the first question, and the next ones need neither Python nor the model
// started again. It ends by itself when none comes for a while, and with this object or this process, however that ends.

#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <chrono>
#include <optional>
#include <utility>

#include "bestmatches.h"
#include "indexquestion.h"
#include "indexworker.h"

class QProcess;

namespace chitra {

class WorkerHelper : public QObject {
    Q_OBJECT
public:
    // From the question to its answer, the start and the model from a slow disk included. Past that it hangs.
    static constexpr std::chrono::milliseconds kDeadline = std::chrono::seconds(60);
    // Without a question. A healthy helper has ended by itself before (SERVE_IDLE_SECONDS, 90): past that it hangs.
    static constexpr std::chrono::milliseconds kMostIdle = std::chrono::seconds(120);

    ~WorkerHelper() override;

    // Loads the model before the first question is known, if no helper runs. Why it can't is for that question to hear.
    void startEarly(const indexworker::Command &command);
    void stop() { m_wanted.reset(); } // no answer will come; the helper stays
    void end(); // nor does the helper stay, until it is asked again
    void forget() { m_recent.clear(); m_outdated = true; } // what the answers were about has changed

signals:
    void answered(const QByteArray &json); // the line the worker printed
    void failed(chitra::IndexProblem problem, const QString &detail);
    void failedUnasked(chitra::IndexProblem problem, const QString &detail); // it said so while nobody waited for an answer

protected:
    WorkerHelper(QObject *parent, std::chrono::milliseconds deadline, std::chrono::milliseconds mostIdle);
    // `request` is the line the worker gets, its "text" what the user wrote. Replaces the one before, if that still
    // waits. `command` starts the helper, if none runs. May answer at once: recent answers are remembered.
    void askFor(const QJsonObject &request, const indexworker::Command &command);

private:
    // Whether this line, which reports no error, answers the request; else why not.
    virtual bool isAnswer(const QJsonObject &request, const QByteArray &line, IndexProblem *problem, QString *detail) const = 0;
    // Whether this answer will still be right when the same is asked again.
    virtual bool lasts(const QByteArray &) const { return true; }

    void start();
    void send();
    void read();
    void ended();
    void broken(IndexProblem problem, const QString &detail, bool hung = false);
    void discard();

    // It is given one question at a time, so a newer one never waits behind others nobody wants.
    std::optional<QJsonObject> m_wanted; // the one to answer
    std::optional<QJsonObject> m_sent;   // the one the helper has now
    indexworker::Command m_command;
    QProcess *m_process = nullptr;
    bool m_proven = false; // it has answered before
    bool m_outdated = false; // forget() came after the question was sent: its answer isn't remembered
    QTimer m_deadline;     // runs only while the helper has a question
    QTimer m_idle;         // and this one only while it has none
    QList<std::pair<QJsonObject, QByteArray>> m_recent; // questions and their answers, newest first
};

// For SearchController and `chitra mcp`. Answers with what `embed` prints.
class DescriptionHelper : public WorkerHelper {
public:
    // The worker's arguments, for IndexQuestion::prepare().
    static QStringList arguments();

    explicit DescriptionHelper(QObject *parent = nullptr, std::chrono::milliseconds deadline = kDeadline, std::chrono::milliseconds mostIdle = kMostIdle)
        : WorkerHelper(parent, deadline, mostIdle) {}
    void ask(const QString &description, const indexworker::Command &command);

private:
    bool isAnswer(const QJsonObject &request, const QByteArray &line, IndexProblem *problem, QString *detail) const override;
};

// For `chitra search --check` and `chitra mcp`. Answers with what `check` prints, which likely() reads.
class CheckHelper : public WorkerHelper {
public:
    static QStringList arguments();
    // How likely each photo answers the question, in the order asked. Empty when it isn't an answer.
    static QList<Likely> likely(const QByteArray &json);

    explicit CheckHelper(QObject *parent = nullptr, std::chrono::milliseconds deadline = kDeadline, std::chrono::milliseconds mostIdle = kMostIdle)
        : WorkerHelper(parent, deadline, mostIdle) {}
    // photos: at least one, each as "source:id".
    void ask(const QString &text, const QStringList &photos, const indexworker::Command &command);

private:
    bool isAnswer(const QJsonObject &request, const QByteArray &line, IndexProblem *problem, QString *detail) const override;
    bool lasts(const QByteArray &line) const override; // not without a p for each: a photo's image may arrive
};

} // namespace chitra
