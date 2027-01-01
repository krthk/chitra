// Keeps the image index up to date by itself (#481): when the app starts, when a sync ends and when
// previews were prepared, it looks whether photos wait to be indexed, and runs `chitra index`
// (IndexJob) one bounded step after the other until none do: the photos on this computer, then
// thumbnails for faces, then larger images for text, and last the text of all other photos (#993).
// No timer: if it can't go on, the next of those moments, or iCloud being there again, tries again.

#pragma once

#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QVariantMap>

#include <functional>

#include "cachelimit.h"
#include "indexquestion.h"

namespace chitra {

class IndexJob;

class AutoIndex : public QObject {
    Q_OBJECT
    // "off" (search.index = "manual", or the demo) | "idle" | "working" | "stopped" (by the user, until the
    // next start of the app) | "battery": it is low | "failed" (once per start)
    Q_PROPERTY(QString state READ state NOTIFY changed)
    // Of "failed": why; "" when it is that uv isn't installed.
    Q_PROPERTY(QString failure READ failure NOTIFY changed)
    // Of "idle": why it doesn't go on although photos may wait. "checking": that isn't known yet |
    // "photos": none has an image here yet | "offline": iCloud is, or signed out | "setting": it may not
    // download any | "room": the cache has none beside what the user opened | "downloads": they didn't
    // help lately | "terminal": `chitra index` runs in one | "": nothing is left
    Q_PROPERTY(QString waitingFor READ waitingFor NOTIFY changed)
    // Photos still to be downloaded for it, those of the running step included.
    Q_PROPERTY(int left READ left NOTIFY changed)
    // It works on this computer for the first time, and the user hasn't dismissed being told so.
    Q_PROPERTY(bool introducing READ isIntroducing NOTIFY changed)
    // What is downloaded besides photos, for that: bytes, 0 when nothing is. Both are at most.
    Q_PROPERTY(double softwareBytes READ softwareBytes NOTIFY changed)
    Q_PROPERTY(double gpuBytes READ gpuBytes NOTIFY changed)
    // About how much the photos still to be downloaded are, in bytes; -1 while that isn't known. That of the
    // larger ones for text is only known once the photos here were looked at: textKnown.
    Q_PROPERTY(double photoBytes READ photoBytes NOTIFY changed)
    Q_PROPERTY(bool textKnown READ isTextKnown NOTIFY changed)
    // search.index = "auto": photos are downloaded, too.
    Q_PROPERTY(bool downloadsPhotos READ downloadsPhotos NOTIFY changed)

public:
    struct Host {
        IndexQuestion::Paths paths;
        std::function<IndexJob *()> job; // created when it is first needed
        std::function<bool()> canDownload;
        std::function<bool()> mayRun;      // false while the library is being removed
        std::function<CacheLimit()> cacheLimit;
        QString powerSupplies = QStringLiteral("/sys/class/power_supply");
        qint64 downloadsAgainMs = 3'600'000; // after downloads that didn't help
        qint64 powerSeenMs = 30'000; // how often a run's progress makes it look at the power supply, at most
        // The app's: ends the run that goes on without its window (indexafterclose.h), and waits for that.
        // Called off this object's thread.
        std::function<void()> takeOver = {};
    };
    // Low: on battery, with less than kLowBattery percent or an unknown charge.
    enum class Power { Mains, Battery, Low };
    // What a look at the catalog, the cache and the power supply says. Reads only.
    struct Look {
        Power power = Power::Mains;
        bool photos = false;     // some have an image here
        QByteArray fingerprint;  // of everything that can give the index new work
        bool settled = false;    // it is as when there was none left…
        int settledLevel = -1;   // …and how far that went (Level)
        QString waitingFor;      // …and what for, then
        bool introduced = false;
        qint64 thumbBytes = 0, previewBytes = 0;
        qint64 ownLargeBytes = 0; // larger images the user opened, not those downloaded for the index
    };
    enum Level { Local, Thumbnails, Everything };

    explicit AutoIndex(Host host, QObject *parent = nullptr);
    ~AutoIndex() override;

    QString state() const { return m_state; }
    QString failure() const { return m_failure; }
    QString waitingFor() const { return m_waitingFor; }
    int left() const { return m_left; }
    double photoBytes() const { return m_photoBytes; }
    bool isTextKnown() const { return m_textKnown; }
    bool isIntroducing() const { return m_introducing; }
    double softwareBytes() const { return m_softwareBytes; }
    double gpuBytes() const { return m_gpuBytes; }
    bool downloadsPhotos() const { return m_mode == QLatin1String("auto"); }

    // The job was created: follows its runs, also those the user starts.
    void watch(IndexJob *job);
    // The setting search.index: "auto", "local" or "manual". A change applies at once.
    void setMode(const QString &mode);
    // There may be work. Cheap when there is none.
    void consider();
    // The index turned out not to answer, whatever was remembered about it. Once per start.
    void doubt();
    // The first image is here. Cheap: called for each.
    void imageArrived() {
        if (m_waitingFor == QLatin1String("photos") && !std::exchange(m_sawImage, true))
            consider();
    }
    // The library is going: forgets what it is about to do. A run is IndexJob's to end.
    void cancel();
    // Whether a run without the window would go on with something, under this setting. For the app as it
    // quits: reads the catalog.
    bool leavesWork(const QString &mode);
    // For whoever isn't running it: why it doesn't go on, by what `look` says and under this setting. As
    // waitingFor(), or "battery", or "app": the next start of the app would go on. "": nothing waits.
    static QString waitingFor(const Look &look, const QString &mode);
    // Calls `then` once no run without the window is left (Host::takeOver): at once if there can't be one. Nothing
    // begins before that. Also when this is destroyed first.
    void whenAlone(std::function<void()> then);
    // The user wants it now: after a stop or a failure, or on a low battery.
    Q_INVOKABLE void resume();
    // Until then, or the next start of the app.
    Q_INVOKABLE void stop();
    Q_INVOKABLE void dismissIntroduction();
    // The run in progress is its own.
    bool isWorking() const { return m_state == QLatin1String("working"); }
    bool isBusy() const { return m_busy; }
    // It stopped that run itself, for a changed setting or because of the battery.
    bool isInterrupting() const { return m_restart || m_batteryLow || m_newSpeed; }

    static Look look(const IndexQuestion::Paths &paths, const QString &powerSupplies);
    static Power power(const QString &powerSupplies);
signals:
    void changed();
    void logged(const QString &line);

private:
    void begin();
    void looked(const Look &look);
    void planned();
    void step(const QString &kind, int fetch);
    void ended(const QString &message, bool failed);
    void progressed();
    void rest(const QString &state, const QString &failure = {});
    void waitFor(const QString &what); // rests as "idle"
    QString waitingStill() const; // what it waited for before, under the setting as it is now
    int faceRoom() const;  // thumbnails that can be downloaded without taking the user's images' place
    bool textRoom() const; // the same of a batch of larger images
    int reach() const;     // the Level that can be reached now
    void setState(const QString &state);

    const Host m_host;
    QString m_mode = QStringLiteral("manual");
    QString m_state = QStringLiteral("off");
    QString m_failure;
    QString m_waitingFor = QStringLiteral("checking");
    int m_left = 0;
    double m_photoBytes = -1;
    bool m_textKnown = false;
    bool m_introducing = false;
    bool m_introduced = false;
    qint64 m_softwareBytes = 0;
    qint64 m_gpuBytes = 0;

    bool m_busy = false;      // from consider() until rest()
    bool m_again = false;     // there may be more work since
    bool m_planning = false;  // the job was asked what there is to do
    bool m_stepping = false;  // the job runs for this
    bool m_restart = false;   // the setting changed: that run is stopped, not the work
    bool m_batteryLow = false; // that run is stopped, and the work rests
    bool m_newSpeed = false;  // that run is stopped, to go on at the other one
    bool m_gentle = false;   // its speed: on battery
    bool m_onCpu = false;    // a step gave up on the GPU: until rest(), the others don't try it again
    bool m_wanted = false;    // by the user: also on a low battery
    bool m_recheck = false;   // whatever was remembered
    bool m_doubted = false;
    bool m_sawImage = false;
    std::function<void()> m_whenAlone;
    bool m_noDownloads = false; // they stopped arriving: not before the next consider()
    bool m_readsOn = false;     // the last local step got further with the photos read last, and left some
    QString m_lastStep;
    QByteArray m_localDone;     // the fingerprint before the last run over the photos here, once it ended well
    QDeadlineTimer m_facesAgain, m_textAgain; // a step didn't help: not again before
    QElapsedTimer m_powerSeen;  // when the power supply was looked at during a step
    int m_generation = 0;       // of looks
    Look m_look;
    QThreadPool m_pool; // one thread
};

} // namespace chitra
