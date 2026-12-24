// Keeps the image index up to date by itself (#481): when the app starts, when a sync ends and when
// previews were prepared, it looks whether photos wait to be indexed, and runs `chitra index`
// (IndexJob) one bounded step after the other until none do: the photos on this computer, then
// thumbnails for faces, then larger images for text. No timer: if it can't go on, the next of those
// moments tries again.

#pragma once

#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QVariantMap>

#include <functional>

#include "indexquestion.h"

namespace chitra {

class IndexJob;

class AutoIndex : public QObject {
    Q_OBJECT
    // "off" (search.index = "manual", or the demo) | "idle" | "working" | "stopped" (by the user, until the
    // next start of the app) | "battery" | "failed" (once per start)
    Q_PROPERTY(QString state READ state NOTIFY changed)
    // Of "failed": why; "" when it is that uv isn't installed.
    Q_PROPERTY(QString failure READ failure NOTIFY changed)
    // Photos still to be downloaded for it, those of the running step included.
    Q_PROPERTY(int left READ left NOTIFY changed)
    // It works on this computer for the first time, and the user hasn't dismissed being told so.
    Q_PROPERTY(bool introducing READ isIntroducing NOTIFY changed)
    // What is downloaded besides photos, for that: bytes, 0 when nothing is. Both are at most.
    Q_PROPERTY(double softwareBytes READ softwareBytes NOTIFY changed)
    Q_PROPERTY(double gpuBytes READ gpuBytes NOTIFY changed)
    // search.index = "auto": photos are downloaded, too.
    Q_PROPERTY(bool downloadsPhotos READ downloadsPhotos NOTIFY changed)

public:
    struct Host {
        IndexQuestion::Paths paths;
        std::function<IndexJob *()> job; // created when it is first needed
        std::function<bool()> canDownload;
        std::function<qint64()> largeImageBudget; // the cache's share for them, in bytes
        QString powerSupplies = QStringLiteral("/sys/class/power_supply");
    };
    // What a look at the catalog, the cache and the power supply says. Reads only.
    struct Look {
        bool battery = false;
        bool photos = false;     // some have an image here
        QByteArray fingerprint;  // of everything that can give the index new work
        QByteArray settled;      // the fingerprint when there was none left…
        int settledLevel = -1;   // …and how far that went (Level)
        bool introduced = false;
        qint64 ownLargeBytes = 0; // larger images the user opened, not those downloaded for the index
    };
    enum Level { Local, Thumbnails, Everything };

    explicit AutoIndex(Host host, QObject *parent = nullptr);
    ~AutoIndex() override;

    QString state() const { return m_state; }
    QString failure() const { return m_failure; }
    int left() const { return m_left; }
    bool isIntroducing() const { return m_introducing; }
    double softwareBytes() const { return m_softwareBytes; }
    double gpuBytes() const { return m_gpuBytes; }
    bool downloadsPhotos() const { return m_mode == QLatin1String("auto"); }

    // The setting search.index: "auto", "local" or "manual". A change applies at once.
    void setMode(const QString &mode);
    // There may be work. Cheap when there is none.
    void consider();
    // The index turned out not to answer, whatever was remembered about it. Once per start.
    void doubt();
    // The user wants it now: after a stop or a failure, or on battery.
    Q_INVOKABLE void resume();
    // Until then, or the next start of the app.
    Q_INVOKABLE void stop();
    Q_INVOKABLE void dismissIntroduction();
    // The run in progress is its own.
    bool isWorking() const { return m_state == QLatin1String("working"); }
    bool isBusy() const { return m_busy; }
    bool isRestarting() const { return m_restart; }

    static Look look(const IndexQuestion::Paths &paths, const QString &powerSupplies);
    static bool onBattery(const QString &powerSupplies);
    // An image downloaded for the index is the first to go when the cache is full: before all the
    // user opened. Unless they opened it since `sinceMs`, it counts as used long ago.
    static void yieldImage(const QString &dbPath, const QString &sourceId, const QString &assetId, qint64 sinceMs);

signals:
    void changed();
    void logged(const QString &line);

private:
    void begin();
    void looked(const Look &look);
    void planned();
    void step(const QString &kind, int fetch);
    void ended(const QString &message, bool failed);
    void rest(const QString &state, const QString &failure = {});
    void setState(const QString &state);

    const Host m_host;
    QString m_mode = QStringLiteral("manual");
    QString m_state = QStringLiteral("off");
    QString m_failure;
    int m_left = 0;
    bool m_introducing = false;
    bool m_introduced = false;
    qint64 m_softwareBytes = 0;
    qint64 m_gpuBytes = 0;

    bool m_connected = false; // to the job
    bool m_busy = false;      // from consider() until rest()
    bool m_again = false;     // there may be more work since
    bool m_planning = false;  // the job was asked what there is to do
    bool m_stepping = false;  // the job runs for this
    bool m_restart = false;   // the setting changed: that run is stopped, not the work
    bool m_forced = false;    // also on battery, and whatever was remembered
    bool m_doubted = false;
    bool m_noDownloads = false; // they stopped arriving: not before the next consider()
    QString m_lastStep;
    int m_before = 0; // photos to download before the last step
    bool m_stuckFaces = false, m_stuckText = false; // a step didn't help: not again before the next start
    Look m_look;
    QThreadPool m_pool; // one thread
};

} // namespace chitra
