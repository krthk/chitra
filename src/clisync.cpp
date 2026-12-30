#include "clisync.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QProcess>
#include <QSettings>
#include <QSocketNotifier>
#include <QTimer>

#include <ctime>
#include <limits>
#include <memory>

#include <poll.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "cachemanager.h"
#include "catalogdb.h"
#include "catalogquery.h"
#include "clicatalog.h"
#include "clifetch.h"
#include "config.h"
#include "indexafterclose.h"
#include "processfd.h"
#include "recorder.h"
#include "syncbridge.h"
#include "syncserver.h"

namespace cli {

using chitra::BackendOptions;
using chitra::defaultBackendOptions;

namespace {

// What keeps a sync from being any use, that is known without asking anybody.
QString whyNoSync(const BackendOptions &paths) {
    const QDir data(paths.dataDir);
    if (!paths.autoStartICloud)
        return QStringLiteral("offline");
    if (data.exists(QStringLiteral("library-removal"))) // chitra-sync's marker
        return QStringLiteral("removing");
    if (data.exists(QStringLiteral("sign-in-needed"))) // gone once the app has signed in
        return QStringLiteral("sign_in");
    if (QSettings(data.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat)
            .value(QStringLiteral("icloud/sync_paused"), false).toBool())
        return QStringLiteral("paused");
    return {};
}

// Not by a clock that has been set back since.
bool isRecent(qint64 epochSec) {
    const qint64 age = qint64(std::time(nullptr)) - epochSec;
    return age >= 0 && age < kSyncEverySec;
}

// Why the last sync came to nothing, if that was a moment ago: chitra-sync's note.
QString failedLately(const QString &dataDir) {
    QFile note(QDir(dataDir).filePath(QStringLiteral("sync-attempt")));
    if (!note.open(QIODevice::ReadOnly) || !isRecent(note.fileTime(QFileDevice::FileModificationTime).toSecsSinceEpoch()))
        return {};
    return QString::fromLatin1(note.read(16));
}

// Whether the passes after a sync go on without the window, as they do once it has closed (#707). Not
// when the settings can't be read: they may say no.
bool workAfterClose(const BackendOptions &paths) {
    QString error;
    const chitra::config::Values config = chitra::config::resolve(chitra::config::readText(paths.configPath, &error));
    return error.isEmpty() && !config.readFailed && config.value(QStringLiteral("icloud.work_after_close")).toBool();
}

// Has chitra-sync sync the library, whoever leaves. Waits for nothing. The process id of what asks for it; 0 if
// it couldn't be started.
qint64 startSync(const BackendOptions &paths) {
    QProcess sidecar;
    sidecar.setProgram(paths.syncExecutable);
    QStringList arguments{QStringLiteral("sync"), QStringLiteral("--db"), QDir(paths.dataDir).filePath(QStringLiteral("catalog.db")),
                          QStringLiteral("--cache-dir"), paths.cacheDir, QStringLiteral("--session-dir"), paths.sessionDir,
                          QStringLiteral("--unless-within"), QString::number(kSyncEverySec)};
    if (workAfterClose(paths))
        arguments << QStringLiteral("--work-after-close");
    if (chitra::rec::configured(paths.configPath))
        arguments << QStringLiteral("--record"); // the server records this sync (diagnostics.record)
    sidecar.setArguments(arguments);
    sidecar.setProcessEnvironment(chitra::syncserver::environment());
    sidecar.setWorkingDirectory(QDir::rootPath());
    sidecar.setStandardInputFile(QProcess::nullDevice());
    sidecar.setStandardOutputFile(QProcess::nullDevice());
    sidecar.setStandardErrorFile(QProcess::nullDevice());
    qint64 pid = 0;
    return !paths.syncExecutable.isEmpty() && sidecar.startDetached(&pid) ? pid : 0;
}

QString startIfDue(const BackendOptions &paths, std::optional<qint64> syncedMs, qint64 *starter) {
    if (syncedMs && isRecent(*syncedMs / 1000))
        return QStringLiteral("current");
    if (const QString why = whyNoSync(paths); !why.isEmpty())
        return why;
    if (chitra::syncserver::isSyncing(paths.dataDir)) // chitra-sync would make one of both: this saves a process
        return QStringLiteral("running");
    if (const QString why = failedLately(paths.dataDir); !why.isEmpty()) // after that: `chitra sync` may be trying again
        return why;
    *starter = startSync(paths);
    return *starter ? QStringLiteral("started") : QStringLiteral("failed");
}

QString ago(qint64 seconds) {
    const auto count = [](qint64 n, const char *one) {
        return QStringLiteral("%1 %2%3 ago").arg(n).arg(QLatin1String(one), n == 1 ? QString() : QStringLiteral("s"));
    };
    return seconds < 2 * 3600 ? count(seconds / 60, "minute")
        : seconds < 48 * 3600 ? count(seconds / 3600, "hour")
                              : count(seconds / 86400, "day");
}

// Why the library isn't up to date.
QString explain(const QString &reason) {
    if (reason == QLatin1String("offline"))
        return QStringLiteral("iCloud can't be reached, or CHITRA_OFFLINE is set");
    if (reason == QLatin1String("sign_in"))
        return QStringLiteral("iCloud needs you to sign in: open Chitra");
    if (reason == QLatin1String("paused"))
        return QStringLiteral("sync is paused in Chitra");
    if (reason == QLatin1String("removing"))
        return QStringLiteral("the library is being removed from this computer");
    if (reason == QLatin1String("stopped"))
        return QStringLiteral("the last sync was stopped with `chitra stop`");
    return QStringLiteral("the last sync failed");
}

struct Outcome {
    QString name = QStringLiteral("running"); // or "synced", "recent", or why not; "stopped" also by the stop fd
    QString message;
    qint64 changed = 0, deleted = 0;
    bool asked = false; // chitra-sync was
};

// Asks chitra-sync for one, and waits until it has ended or for timeoutSec (0: as long as it takes). joinOnly: of
// a server that runs; none is started.
class SyncGuest {
public:
    explicit SyncGuest(const BackendOptions &paths, bool joinOnly = false)
        : m_db(QDir(paths.dataDir).filePath(QStringLiteral("catalog.db"))), m_cache(&m_db, paths.cacheDir),
          m_source(&m_db, &m_cache, paths.sessionDir, paths.syncExecutable),
          m_record(chitra::rec::configured(paths.configPath)) {
        m_source.setWorkAfterClose(workAfterClose(paths));
        if (joinOnly)
            m_source.setStartsNoServer();
    }

    // unlessWithinSec: as ICloudSource::requestSync(). stopFd, if given: readable ends the wait, as "stopped".
    Outcome sync(int timeoutSec, int unlessWithinSec = kSyncEverySec, int stopFd = -1) {
        QEventLoop loop;
        Outcome outcome;
        bool ended = false;
        const auto end = [&](const Outcome &how) {
            if (std::exchange(ended, true))
                return;
            outcome = how;
            loop.quit();
        };
        bool asked = false;
        QObject::connect(&m_source, &chitra::ICloudSource::authRequired, &loop, [&](const QString &state) {
            if (state == QLatin1String("resuming"))
                return;
            if (state == QLatin1String("authenticated")) {
                if (!std::exchange(asked, true))
                    m_source.requestSync(unlessWithinSec);
                return;
            }
            const bool cantRun = state == QLatin1String("sidecar_missing") || state == QLatin1String("library_not_lockable");
            // A sync that was asked for has its own answer to come, but not from a server that has gone.
            if (asked && m_source.isRunning())
                return;
            end({cantRun                              ? QStringLiteral("failed")
                 : state == QLatin1String("offline")  ? QStringLiteral("offline")
                                                      : QStringLiteral("sign_in"),
                 whyNoSession(state)});
        });
        QObject::connect(&m_source, &chitra::ICloudSource::commandFailed, &loop,
                         [&](int, const QString &message) { end({QStringLiteral("failed"), message}); });
        QObject::connect(&m_source, &chitra::ICloudSource::syncEnded, &loop, [&](const QJsonObject &answer) {
            const QString reason = answer.value(QStringLiteral("reason")).toString();
            end({reason.isEmpty() ? QStringLiteral("synced") : reason, answer.value(QStringLiteral("message")).toString(),
                 answer.value(QStringLiteral("changed")).toInteger(), answer.value(QStringLiteral("deleted")).toInteger()});
        });
        std::unique_ptr<QSocketNotifier> stop;
        if (stopFd >= 0) {
            stop = std::make_unique<QSocketNotifier>(stopFd, QSocketNotifier::Read);
            QObject::connect(stop.get(), &QSocketNotifier::activated, &loop, [&] { end({QStringLiteral("stopped"), QString()}); });
        }
        m_source.setDownloadsOnly();
        m_source.setRecord(m_record);
        m_source.start();
        if (timeoutSec > 0)
            QTimer::singleShot(timeoutSec * 1000, &loop, &QEventLoop::quit);
        if (!ended)
            loop.exec();
        QObject::disconnect(&m_source, nullptr, &loop, nullptr);
        outcome.asked = asked;
        return outcome;
    }

private:
    chitra::CatalogDb m_db; // not opened: chitra-sync writes what it finds
    chitra::CacheManager m_cache;
    chitra::ICloudSource m_source; // stops chitra-sync and waits for it as it goes
    bool m_record = false; // diagnostics.record
};

QJsonValue isoTime(std::optional<qint64> epochMs) {
    return epochMs ? QJsonValue(QDateTime::fromSecsSinceEpoch(*epochMs / 1000).toUTC().toString(Qt::ISODate)) : QJsonValue();
}

} // namespace

QJsonObject freshness(const BackendOptions &paths, chitra::query::Catalog &catalog) {
    const std::optional<qint64> synced = catalog.lastSyncMs();
    qint64 starter = 0;
    const QString sync = startIfDue(paths, synced, &starter);
    if (starter) // the new photos are indexed once it has ended (#759)
        chitra::indexafterclose::startWhenSynced(paths, starter);
    return {{QStringLiteral("synced_at"), isoTime(synced)}, {QStringLiteral("sync"), sync}};
}

bool waitForSync(const BackendOptions &paths, qint64 starter, int stopFd) {
    // It ends once the server has taken the request or turned it down, which then shows.
    if (starter > 0) {
        if (const chitra::Fd process(int(::syscall(SYS_pidfd_open, pid_t(starter), 0))); process.fd >= 0) {
            pollfd fds[] = {{process.fd, POLLIN, 0}, {stopFd, POLLIN, 0}};
            while (::poll(fds, 2, -1) < 0 && errno == EINTR) {
            }
            if (fds[1].revents != 0)
                return false;
        }
    }
    const auto lastSync = [&paths]() -> std::optional<qint64> {
        chitra::query::Catalog catalog(paths.dataDir, paths.cacheDir);
        QString error;
        return catalog.open(&error) ? catalog.lastSyncMs() : std::nullopt;
    };
    // As every sync before counts as recent, the request joins one that reads the photos' changes, and starts none.
    // Not when there was none: then it would.
    if (!whyNoSync(paths).isEmpty() || !lastSync())
        return false;
    if (chitra::syncserver::isSyncing(paths.dataDir)
        && SyncGuest(paths, /*joinOnly=*/true).sync(0, std::numeric_limits<int>::max(), stopFd).name == QLatin1String("stopped"))
        return false;
    const std::optional<qint64> last = lastSync(); // also of a sync that ended before it could be joined
    return last && isRecent(*last / 1000);
}

void noteAge(const QJsonObject &freshness) {
    const QString state = freshness.value(QStringLiteral("sync")).toString();
    if (state == QLatin1String("current"))
        return;
    const QDateTime synced = QDateTime::fromString(freshness.value(QStringLiteral("synced_at")).toString(), Qt::ISODate);
    const QString when = synced.isValid()
        ? QStringLiteral("last synced with iCloud %1").arg(ago(std::max<qint64>(0, synced.secsTo(QDateTime::currentDateTimeUtc()))))
        : QStringLiteral("no sync with iCloud recorded yet");
    note(QStringLiteral("%1; %2").arg(when, state == QLatin1String("started")  ? QStringLiteral("syncing now")
                                            : state == QLatin1String("running") ? QStringLiteral("a sync is running")
                                                                                : explain(state)));
}

void addNotIndexed(QJsonObject *freshness, qint64 photos) {
    freshness->insert(QStringLiteral("not_indexed"), photos);
    if (photos > 0)
        note(QStringLiteral("%1 not indexed yet, so recent photos may be missing here")
                 .arg(photos == 1 ? QStringLiteral("1 photo is") : QStringLiteral("%1 photos are").arg(photos)));
}

int runSync(const QStringList &args) {
    const QString command = QStringLiteral("sync");
    QCommandLineParser parser;
    for (const char *name : {"json", "help"})
        parser.addOption(QCommandLineOption(QLatin1String(name)));
    parser.addOption(QCommandLineOption(QStringLiteral("timeout"), QString(), QStringLiteral("value")));
    QStringList rest = args;
    rest.removeAt(1);
    if (!parser.parse(rest))
        return usageError(command, parser.errorText());
    if (parser.isSet(QStringLiteral("help"))) {
        out(QStringLiteral(
            "Usage: chitra sync [--timeout <seconds>] [--json]\n"
            "\n"
            "Reads what is new in iCloud and waits until the library here is up to date, whether or not\n"
            "Chitra's window is open. Does nothing within 5 minutes of the last sync.\n"
            "\n"
            "  --timeout    Wait no longer than this; the sync continues in the background\n"
            "\n"
            "The other commands start a sync like this by themselves when the last one is more than 5\n"
            "minutes ago, and don't wait for it."));
        return 0;
    }
    if (!parser.positionalArguments().isEmpty())
        return usageError(command, QStringLiteral("unexpected argument \"%1\"").arg(parser.positionalArguments().first()));
    int timeoutSec = 0;
    if (parser.isSet(QStringLiteral("timeout"))) {
        bool ok = false;
        timeoutSec = parser.value(QStringLiteral("timeout")).toInt(&ok);
        if (!ok || timeoutSec < 1 || timeoutSec > 86400)
            return usageError(command, QStringLiteral("--timeout is from 1 to 86400 seconds"));
    }

    const BackendOptions paths = defaultBackendOptions();
    chitra::query::Catalog catalog(paths.dataDir, paths.cacheDir);
    QString error;
    if (!catalog.open(&error, chitra::query::Catalog::Upgrade::WhenAlone)) // also: chitra-sync then has nothing to migrate
        return runtimeError(error);

    Outcome outcome;
    qint64 starter = 0;
    if (const QString why = whyNoSync(paths); !why.isEmpty()) {
        outcome.name = why;
    } else if (const std::optional<qint64> last = catalog.lastSyncMs();
               last && isRecent(*last / 1000) && !chitra::syncserver::isRunning(paths.dataDir)) {
        outcome.name = QStringLiteral("recent"); // as chitra-sync would say, but only once it has asked Apple about the session
    } else {
        outcome = SyncGuest(paths).sync(timeoutSec);
        // Else it goes on by itself. This one had yet to start chitra-sync, or to have the session resumed.
        if (outcome.name == QLatin1String("running") && !outcome.asked && !(starter = startSync(paths)))
            outcome.name = QStringLiteral("failed");
    }

    const QString synced = isoTime(catalog.lastSyncMs()).toString();
    const bool upToDate = outcome.name == QLatin1String("synced") || outcome.name == QLatin1String("recent");
    if (parser.isSet(QStringLiteral("json"))) {
        QJsonObject result{{QStringLiteral("outcome"), outcome.name},
                           {QStringLiteral("changed"), outcome.changed},
                           {QStringLiteral("deleted"), outcome.deleted},
                           {QStringLiteral("synced_at"), synced.isEmpty() ? QJsonValue() : QJsonValue(synced)}};
        if (!outcome.message.isEmpty())
            result.insert(QStringLiteral("message"), outcome.message);
        out(QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact)));
    } else if (outcome.name == QLatin1String("synced")) {
        out(outcome.changed + outcome.deleted == 0
                ? QStringLiteral("Up to date: nothing new in iCloud.")
                : QStringLiteral("Up to date: %1 added or changed, %2 deleted.").arg(outcome.changed).arg(outcome.deleted));
    } else if (outcome.name == QLatin1String("recent")) {
        out(QStringLiteral("Up to date: the last sync was less than %1 minutes ago.").arg(kSyncEverySec / 60));
    } else if (outcome.name == QLatin1String("running")) {
        out(QStringLiteral("Still syncing in the background; `chitra status` shows its progress."));
    } else {
        note(QStringLiteral("not synced: %1").arg(outcome.message.isEmpty() ? explain(outcome.name) : outcome.message));
    }
    if (outcome.name == QLatin1String("synced"))
        chitra::indexafterclose::startAfterSync(paths);
    else if (outcome.name == QLatin1String("running")) // once that has ended (#759)
        chitra::indexafterclose::startWhenSynced(paths, starter);
    return upToDate || outcome.name == QLatin1String("running") ? 0 : 1;
}

} // namespace cli
