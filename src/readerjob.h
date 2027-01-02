// The model that checks photos (#994), for the setting search.check: whether this computer can use it, getting it ready
// with the worker's `reader get`, and removing it. Its state is a line in Preferences and nowhere else. Created when the
// setting is on or Preferences opens. Nothing is polled: it asks the worker at those two moments and when a search has given
// up on checks. What failed is tried again by Retry, and most of it the next time the app starts.

#pragma once

#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QSemaphore>
#include <QString>
#include <QThreadPool>
#include <QTimer>

#include <chrono>
#include <memory>

#include "backendoptions.h"
#include "indexquestion.h"
#include "indexworker.h"

class QProcess;

namespace chitra {

class ReaderJob : public QObject {
    Q_OBJECT
    // The model runs on this computer, by the last answer: of now or, until there is one, of an earlier start.
    Q_PROPERTY(bool compatible READ isCompatible NOTIFY compatibleChanged)
    // Why it can't be used, or with the setting on, how far it is. "": nothing to say.
    Q_PROPERTY(QString statusText READ statusText NOTIFY changed)
    Q_PROPERTY(bool failed READ hasFailed NOTIFY changed) // retry() is the way out

public:
    // How long the worker has to say whether it can be used: a driver may hang. Long, as a busy disk may keep it waiting.
    static constexpr std::chrono::milliseconds kAnswerWait = std::chrono::seconds(120);
    // And how long `reader get` may print nothing, for the same reason. Long, as it reads up to 4.3 GB between two lines: what
    // an interrupted download left, or its file and CUDA before the self-check.
    static constexpr std::chrono::milliseconds kSilence = std::chrono::minutes(15);

    // compatible: as it was last told.
    ReaderJob(const IndexQuestion::Paths &paths, BackendOptions::Reader may, const QString &powerSupplies = {}, bool compatible = false,
              QObject *parent = nullptr);
    ~ReaderJob() override; // ends a run, which goes on at the next start

    // The setting. On: gets the model ready if it isn't, but not as the app starts on a low battery. Off: ends that.
    void setOn(bool on, bool atStart = false);
    void removeModel(); // after setOn(false). On again waits for it.
    // Preferences opens: asks the worker, unless it is known or under way. Nothing that failed is tried again.
    Q_INVOKABLE void look();
    Q_INVOKABLE void retry(); // what there is stays
    void checkingStopped(); // a search gave up on checks: asks whether the model is still there
    void indexChanged();    // its software may be here now
    void setAnswerWait(std::chrono::milliseconds wait) { m_deadline.setInterval(wait); } // for tests
    void setSilence(std::chrono::milliseconds wait) { m_silence.setInterval(wait); }     // for tests

    bool isReady() const { return m_on && m_state == State::Ready; }
    bool isCompatible() const { return m_compatible; }
    bool isAsking() const { return m_asking; } // for tests
    bool hasFailed() const { return m_state >= State::DownloadFailed; }
    QString statusText() const;

signals:
    void changed();
    void compatibleChanged();
    void readyChanged(); // isReady()
    void logged(const QString &line);

private:
    enum class State {
        Unknown, SampleLibrary, NoUv, NoSoftware, NoGpu, OldDriver, OldGpu, GpuMemory,
        Usable,
        Downloading, Preparing, Ready,
        DownloadFailed, // from here on
        NoSpace, GpuBusy, LowBattery, Stopped, BrokenGpu, Broken,
    };

    enum class After { Nothing, ChecksFailed, GpuFailed }; // why it is asked, for its one answer

    void ask(bool background, bool atStart = false);
    void noAnswer(IndexProblem problem, const QString &detail);
    void goOn(bool ready, After after);
    void takeStatus(const QJsonObject &status);
    void get();
    bool endRun();
    void readLines();
    void show(const QJsonObject &event);
    void finished();
    void setCompatible(bool compatible);
    void setState(State state, qint64 done = 0, qint64 total = 0);

    const IndexQuestion::Paths m_paths;
    const BackendOptions::Reader m_may;
    const QString m_powerSupplies;
    bool m_compatible;
    bool m_on = false;
    State m_state = State::Unknown;
    QString m_shown; // the text, as it was last told
    qint64 m_done = 0, m_total = 0; // of the download; 0: not known
    qint64 m_missing = 0;           // to download, by the last answer
    qint64 m_needed = 0;            // free disk space, as the last run said; 0: it didn't
    bool m_asking = false;
    bool m_brokeBefore = false; // with this version of the app
    bool m_software = false;    // uv has what it runs on, by the last answer
    bool m_hasIndex = false;    // these three as the last question found them
    bool m_batteryLow = false;  // and the app starts
    bool m_indexChanged = false; // while it is asked
    After m_after = After::Nothing;
    int m_generation = 0;       // of questions
    IndexQuestion m_question;
    QTimer m_deadline; // while that is out
    indexworker::Command m_get;
    QProcess *m_process = nullptr;
    QTimer m_silence;              // since its last line, when one is due
    QPointer<QProcess> m_ending;   // the last one that was killed, and a permit once it is gone
    std::shared_ptr<QSemaphore> m_ended;
    QElapsedTimer m_began;
    QString m_errorCode, m_errorText;
    QThreadPool m_pool; // one thread, so that a killed run is gone and a removal over before the next question
};

} // namespace chitra
