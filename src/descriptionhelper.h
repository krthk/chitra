// Turns descriptions into the vectors photos are ranked by, with the image index worker's `embed --serve`
// (docs/architecture.md, "Image index"). That process is started by the first description and kept for the
// next ones, which then need neither Python nor the model started again. It ends by itself when none comes for a
// while, and with this object or this process, however that ends. For SearchController and `chitra mcp`.

#pragma once

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>

#include <chrono>
#include <optional>
#include <utility>

#include "indexquestion.h"
#include "indexworker.h"

class QProcess;

namespace chitra {

class DescriptionHelper : public QObject {
    Q_OBJECT
public:
    // From the question to its answer, the start and the model from a slow disk included. Past that it hangs.
    static constexpr std::chrono::milliseconds kDeadline = std::chrono::seconds(60);

    // The worker's arguments, for IndexQuestion::prepare().
    static QStringList arguments();

    explicit DescriptionHelper(QObject *parent = nullptr, std::chrono::milliseconds deadline = kDeadline);
    ~DescriptionHelper() override { discard(); }

    // Replaces the description before, if that one still waits. `command` starts the helper, if none runs.
    // May answer at once: recent descriptions are remembered.
    void ask(const QString &description, const indexworker::Command &command);
    void stop() { m_wanted.reset(); } // no answer will come; the helper stays

signals:
    void answered(const QByteArray &json); // as `embed` prints it
    void failed(chitra::IndexProblem problem, const QString &detail);

private:
    void start();
    void send();
    void read();
    void ended();
    void broken(IndexProblem problem, const QString &detail, bool hung = false);
    void discard();

    // It is given one description at a time, so a newer one never waits behind others nobody wants.
    std::optional<QString> m_wanted; // the one to answer
    std::optional<QString> m_sent;   // the one the helper has now
    indexworker::Command m_command;
    QProcess *m_process = nullptr;
    bool m_proven = false; // it has answered before
    QTimer m_deadline;     // runs only while the helper has a description
    QList<std::pair<QString, QByteArray>> m_recent; // descriptions and their answers, newest first
};

} // namespace chitra
