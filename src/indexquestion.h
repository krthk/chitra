// One question to the image index worker, asked by the window without waiting for it: what is
// indexed (IndexJob). Also why it has no answer, for every question to it (WorkerHelper has the others).

#pragma once

#include <QObject>
#include <QString>
#include <QStringList>

#include "indexworker.h"

class QProcess;

namespace chitra {

// Why the index has no answer.
enum class IndexProblem {
    None,
    NoIndex,      // `chitra index` has not run
    OtherVersion, // the index is from another version
    NoText,       // no photo's text has been read yet
    NoFaces,      // nor looked at for faces
    NoPicture,    // no reference picture of the person here
    NotIndexed,   // the photo to find others like has no vector yet
    NoUv,         // uv isn't installed
    NoRuntime,    // uv no longer has what the worker needs
    SampleLibrary,
    NoChecker,    // the reader isn't here: what checks photos
    GpuBusy,      // or has no room on the GPU now
    Failed,
};
QString indexProblemKey(IndexProblem problem); // for QML: "no-index"; "" for None
IndexProblem indexProblemOf(const QString &code); // of the worker's failure, or IndexReader's

class IndexQuestion : public QObject {
    Q_OBJECT
public:
    struct Paths {
        QString dataDir;
        QString cacheDir;
        bool sampleLibrary = false; // `chitra index` would index the user's own library
    };
    struct Prepared {
        IndexProblem problem = IndexProblem::None; // set: there is no point in asking
        QString error;
        indexworker::Command command;
    };
    // Looks for the index and the worker on disk: not for the GUI thread.
    static Prepared prepare(const QStringList &arguments, const Paths &paths);

    explicit IndexQuestion(QObject *parent = nullptr) : QObject(parent) {}
    ~IndexQuestion() override { stop(); }

    // Stops the one before. `background`: nobody waits for the answer.
    void ask(const indexworker::Command &command, bool background = false);
    void stop();                                   // no answer will come from it
    void kill();                                   // the same, for one that may hang: with every process of it

signals:
    void answered(const QByteArray &json);
    void failed(chitra::IndexProblem problem, const QString &detail);

private:
    QProcess *letGo();
    void finished();

    QProcess *m_worker = nullptr; // let go of when it is told to stop
};

} // namespace chitra
