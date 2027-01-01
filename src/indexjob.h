// Setting up and extending the image index from the window (#467): what it would take, for the
// sheet that asks first, and the run itself. The run is `chitra index` as a child process, so
// what it does, downloads and prints is what the command does (cliindex.cpp); this only starts
// it, reads its JSON lines as they arrive, and stops it. When, is up to the user or to AutoIndex.

#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QObject>
#include <QStringList>
#include <QThreadPool>
#include <QVariantMap>

#include <functional>

#include "indexquestion.h"

class QProcess;

namespace chitra {

class IndexJob : public QObject {
    Q_OBJECT
    // What start() would do, asked for with check():
    //   ready: false while that is being found out; problem: "" | "no-uv" | "failed"
    //   setup: there is something to set up before everything can be searched; else more photos are looked at, for `kind`
    //   download, gpuDownload: bytes of models and software; 0 when they are here. The second is at most.
    //   atMost: the first is, too
    //   gpu: "yes" | "no" | "unknown" (what would tell isn't installed yet)
    //   local: photos on this computer wait to be looked at
    //   fetch, fetchBytes, left: photos to download from iCloud, how much that is (0: not known), and
    //   how many are left for another time
    //   looked: by stage, the photos that needn't be looked at any more
    //   Asked for "all" (AutoIndex): faces, text: photos to download for these, instead of the last three;
    //   also with setup, when the text isn't known yet. onlyLast: of `local`, only what comes after all downloads:
    //   the names of faces, and the text of photos that don't look like they hold any (others)
    Q_PROPERTY(QVariantMap plan READ plan NOTIFY planChanged)
    Q_PROPERTY(bool running READ isRunning NOTIFY runningChanged)
    Q_PROPERTY(bool stopping READ isStopping NOTIFY statusChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusChanged)
    // Of the step in statusText; "" while that can't be told.
    Q_PROPERTY(QString timeLeft READ timeLeft NOTIFY statusChanged)

public:
    // `command`: this program. Empty: there is none to run (tests).
    IndexJob(const IndexQuestion::Paths &paths, const QStringList &command, std::function<bool()> canDownload,
             std::function<bool()> mayRun = [] { return true; }, QObject *parent = nullptr);
    ~IndexJob() override;

    QVariantMap plan() const { return m_plan; }
    bool isRunning() const { return m_process; }
    bool isStopping() const { return m_stopping; }
    QString statusText() const { return m_statusText; }
    QString timeLeft() const { return m_timeLeft; }
    // The same as numbers, for `chitra status`: "phase" ("images", "text", "faces" or "fetch"), "done", "total".
    QJsonObject progress() const { return m_progress; }

    // kind: "faces" or "text", what more photos are wanted for.
    Q_INVOKABLE void check(const QString &kind);
    QString kind() const { return m_kind; }
    Q_INVOKABLE void cancelCheck();
    // What the plan says. False when there is nothing to do or it can't be done now.
    Q_INVOKABLE bool start();
    // One step of what the plan for "all" says: "local", or "faces" or "text" with as many photos to download.
    // gentle: on battery, sparing the processor. onCpu: without the GPU, which the work before had to give up on.
    bool startStep(const QString &kind, int fetch, bool gentle, bool onCpu);
    // Whether `gentle` makes a difference to what it is at: not to a download, on a GPU or to naming, as far as it says.
    bool heedsGentle() const { return m_heedsGentle; }
    // Of the last run, once it has ended.
    bool wasStopped() const { return m_wasStopped; }
    bool wasSetup() const { return m_setup; }
    bool succeeded() const { return m_succeeded; } // the photos here were looked at, whatever became of the downloads
    // Only the app can download where the library is stored: `chitra index` can't, now or later.
    bool isNotShareable() const { return m_outcome == QLatin1String("not_shareable"); }
    int photosRead() const { return m_read; } // of those downloaded, for their text or faces
    // It read some of the photos that come last and left more, once its time for them was over: another run gets further.
    bool readsOn() const { return m_readsOn; }
    // There is a GPU, but its software couldn't be installed or it failed: the run went on without it.
    bool gaveUpOnGpu() const { return m_gaveUpOnGpu; }
    QString errorCode() const { return m_errorCode; }
    // It ends the batch it is at; everything done so far is kept.
    Q_INVOKABLE void stop();
    // Its library is going: stops it without a word, and a check.
    void abandon();
    // Stops it and a check, and calls `then` once its process is gone, instead of ended(): at once if there is none.
    // Also when this is destroyed before that, which waits for a run to end and kills one that takes too long.
    void stopThen(std::function<void()> then);

signals:
    void planChanged();
    void runningChanged();
    void statusChanged();
    // Over, however it ended. `failed`: message says why.
    void ended(const QString &message, bool failed);
    // Over without ended(): its library is going.
    void abandoned();
    void logged(const QString &line);

private:
    void setPlan(QVariantMap plan);
    // step: AutoIndex goes on with what it leaves. Else it stays until no photos are left to read. The larger images of a
    // step are the first to leave a full cache; there has to be room for a batch.
    void launch(const QString &kind, int fetch, bool step = false, bool gentle = false, bool onCpu = false);
    void takeStatus(const QJsonObject &status);
    void readLines();
    void show(const QJsonObject &event);
    void setStatus(const QString &text, double secondsLeft = -1);
    void finished();

    const IndexQuestion::Paths m_paths;
    const QStringList m_command;
    const std::function<bool()> m_canDownload;
    const std::function<bool()> m_mayRun; // false while the library is being removed
    std::function<void()> m_then;
    QString m_kind;
    QVariantMap m_plan;
    int m_generation = 0;
    IndexQuestion m_question;
    QProcess *m_process = nullptr;
    bool m_setup = false; // the run, not the plan
    bool m_stopping = false;
    bool m_wasStopped = false;
    bool m_succeeded = false;
    bool m_heedsGentle = true;
    bool m_readsOn = false;
    bool m_gaveUpOnGpu = false;
    QString m_statusText;
    QString m_timeLeft;
    QJsonObject m_progress;
    QString m_errorCode;
    QString m_outcome; // of the downloads
    qint64 m_left = 0;
    int m_failed = 0; // of the downloads
    int m_read = 0;
    QVariantMap m_looked; // the plan's and those since, while the run is at the photos here
    qint64 m_others = 0; // of m_looked, those the stage it is at doesn't look at
    qint64 m_before = 0; // and those of them it counts on from
    bool m_downloadSkipped = false; // iCloud was offline from the start
    QThreadPool m_pool; // one thread
};

} // namespace chitra
