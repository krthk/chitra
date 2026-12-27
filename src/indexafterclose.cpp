#include "indexafterclose.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QSettings>
#include <QSocketNotifier>

#include <csignal>
#include <cstdio>
#include <memory>

#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "autoindex.h"
#include "buildinfo.h"
#include "cachepass.h"
#include "clisync.h"
#include "detached.h"
#include "indexjob.h"
#include "processfd.h"
#include "processlock.h"
#include "recorder.h"
#include "singleinstance.h"
#include "syncserver.h"
#include "thumbnailcap.h"

namespace chitra::indexafterclose {

namespace {

constexpr int kStopMs = 10000; // IndexJob gives a run 3 s to end, then kills it
constexpr int kStartMs = 5000; // takes about 0.1 s
constexpr int kReportBytes = 128; // each replaces the one before

QByteArray inData(const QString &dataDir, const char *name) {
    return QFile::encodeName(QDir(dataDir).filePath(QLatin1String(name)));
}

QByteArray lockPath(const QString &dataDir) { return inData(dataDir, "index-after-close.lock"); }

int g_stopPipe[2] = {-1, -1};

void askedToStop(int) {
    const int savedErrno = errno;
    [[maybe_unused]] const ssize_t written = ::write(g_stopPipe[1], "", 1);
    errno = savedErrno;
}

// Whether a run after a sync has something to do now, that it may.
bool due(const Backend::Options &options) {
    // The app looks for itself after a sync. Either may be missing: the session bus, or the app's connection.
    if (SingleInstance::isRunning()
        || syncserver::report(options.dataDir).value_or(QJsonObject()).value(QStringLiteral("app")).toBool())
        return false;
    const AutoIndex::Look look = AutoIndex::look({options.dataDir, options.cacheDir, false}, options.powerSupplies);
    // Never before the user was told what the first run downloads: the notice is the window's.
    return look.photos && look.introduced && look.power != AutoIndex::Power::Low && !(look.settled && look.waitingFor.isEmpty());
}

} // namespace

std::optional<config::Values> allowed(const Backend::Options &options) {
    const QDir data(options.dataDir);
    if (!options.autoIndex || options.demo || data.exists(QStringLiteral("library-removal"))) // chitra-sync's marker
        return std::nullopt;
    QString error;
    const config::Values config = config::resolve(config::readText(options.configPath, &error));
    if (!error.isEmpty() || config.readFailed || !config.value(QStringLiteral("icloud.work_after_close")).toBool()
        || config.value(QStringLiteral("search.index")).toString() == QLatin1String("manual")
        || QSettings(data.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat)
               .value(QStringLiteral("icloud/sync_paused"), false).toBool())
        return std::nullopt;
    return config;
}

void start(const QStringList &program) {
    startDetached(QStringList(program) << QStringLiteral("index-after-close"), kStartMs); // it says so once it holds the lock
}

void startAfterSync(const Backend::Options &options) {
    if (options.startIndexAfterClose && allowed(options) && due(options))
        options.startIndexAfterClose();
}

void startWhenSynced(const Backend::Options &options, qint64 starter) {
    // The rest once it has ended: not here, where the server may take seconds to answer whether the app is open.
    if (options.startIndexAfterClose && allowed(options))
        startDetached(QStringList(options.program) << QStringLiteral("index-after-close") << QStringLiteral("--after-sync")
                                                   << QString::number(starter),
                      0);
}

int run(const QStringList &args) {
    QCoreApplication *const app = QCoreApplication::instance(); // qApp says it is a QGuiApplication
    const Backend::Options options = Backend::defaultOptions();
    std::optional<config::Values> config = allowed(options);
    if (!config || ::pipe2(g_stopPipe, O_CLOEXEC | O_NONBLOCK) != 0)
        return 0;
    // Before the lock: whoever sees that may send the signal.
    std::signal(SIGTERM, askedToStop);
    std::signal(SIGINT, askedToStop);
    // Held until this process ends. Not opened again here: closing that would give the lock up.
    const int lock = ::open(lockPath(options.dataDir).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (!takeLock(lock) || ::ftruncate(lock, 0) != 0)
        return 0;
    // Before the log, which is of the last run: this one may come to none.
    if (args.value(2) == QLatin1String("--after-sync")) {
        const QByteArray line = QByteArray(R"({"phase":"sync"})").leftJustified(kReportBytes);
        if (::pwrite(lock, line.constData(), size_t(line.size()), 0) != line.size()
            || !cli::waitForSync(options, args.value(3).toLongLong(), g_stopPipe[0]) || !(config = allowed(options))
            || !due(options) || ::ftruncate(lock, 0) != 0)
            return 0;
    }
    // Of this run only: a few lines.
    if (const Fd log(::open(inData(options.dataDir, "index-after-close.log").constData(),
                            O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)); log.fd >= 0)
        ::dup2(log.fd, STDERR_FILENO);
    sayStarted(); // to start()
    const auto say = [](const QString &line) { std::fprintf(stderr, "%s\n", qPrintable(line)); };

    // diagnostics.record: this run is in the recording too, as a session of its own ("proc": "index").
    // The window has gone, so it usually takes the ring; else it records in memory (recorder.h).
    const char *why = "done";
    const int64_t began = rec::now();
    if (config->value(QStringLiteral("diagnostics.record")).toBool()
        && rec::start(rec::defaultDirectory(), {{QStringLiteral("proc"), QStringLiteral("index")},
                                                {QStringLiteral("version"), QStringLiteral(CHITRA_VERSION)},
                                                {QStringLiteral("commit"), buildCommit()},
                                                {QStringLiteral("exe"), QCoreApplication::applicationFilePath()}}))
        rec::indexRun(0, nullptr);
    const auto recorded = qScopeGuard([&] {
        rec::indexRun(began, why);
        rec::stop();
    });

    const QDir data(options.dataDir);
    const IndexQuestion::Paths paths{options.dataDir, options.cacheDir, false};
    // Nobody signs in here. One download that finds no session ends them all: AutoIndex asks for none after it.
    const auto canDownload = [data] { return !data.exists(QStringLiteral("sign-in-needed")); };

    std::unique_ptr<IndexJob> job; // goes after the AutoIndex that could go on with it
    std::unique_ptr<AutoIndex> index;
    std::optional<CacheLimit> cacheLimit; // measured once for each run of the job, which is what changes the cache
    AutoIndex::Host host;
    host.paths = paths;
    host.job = [&] {
        if (!job) {
            job = std::make_unique<IndexJob>(paths, options.program, canDownload);
            QObject::connect(job.get(), &IndexJob::logged, job.get(), say);
            QObject::connect(job.get(), &IndexJob::statusChanged, job.get(), [job = job.get(), lock] {
                const QByteArray line = QJsonDocument(job->progress()).toJson(QJsonDocument::Compact).leftJustified(kReportBytes);
                [[maybe_unused]] const ssize_t written = ::pwrite(lock, line.constData(), size_t(line.size()), 0);
            });
            QObject::connect(job.get(), &IndexJob::ended, job.get(), [&cacheLimit] { cacheLimit.reset(); });
            index->watch(job.get());
        }
        return job.get();
    };
    host.canDownload = canDownload;
    host.mayRun = [] { return true; }; // only the app removes the library, and it ended this first
    host.cacheLimit = [&] {
        if (!cacheLimit)
            cacheLimit = cacheLimitFor(cachelimit::fixedBytes(config->value(QStringLiteral("cache.limit_gb"))), options.cacheDir,
                                       ThumbnailCap::measure(data.filePath(QStringLiteral("catalog.db"))));
        return *cacheLimit;
    };
    host.powerSupplies = options.powerSupplies;
    index = std::make_unique<AutoIndex>(std::move(host));
    QObject::connect(index.get(), &AutoIndex::logged, index.get(), say);

    QSocketNotifier stopped(g_stopPipe[0], QSocketNotifier::Read);
    QObject::connect(&stopped, &QSocketNotifier::activated, app, [&why] {
        why = "asked_to_stop"; // the app opened, or `chitra stop`
        QCoreApplication::quit();
    });
    index->setMode(config->value(QStringLiteral("search.index")).toString());
    if (!index->isBusy()) {
        why = "nothing_to_do";
        return 0;
    }
    QObject::connect(index.get(), &AutoIndex::changed, app, [&index] {
        if (!index->isBusy())
            QCoreApplication::quit();
    });
    QCoreApplication::exec();
    if (index->state() == QLatin1String("failed")) { // not its text: there is none when uv is missing
        why = "failed";
        if (!index->failure().isEmpty())
            say(index->failure());
        rec::error(index->failure().isEmpty() ? QStringLiteral("no-uv") : index->failure());
    }
    index.reset();
    job.reset(); // stops what still runs
    return 0;
}

std::optional<QJsonObject> report(const QString &dataDir) {
    const Fd file(::open(lockPath(dataDir).constData(), O_RDWR | O_CLOEXEC));
    if (lockHolder(file.fd) == 0)
        return std::nullopt;
    QByteArray line(kReportBytes, '\0');
    line.truncate(std::max<ssize_t>(0, ::pread(file.fd, line.data(), size_t(line.size()), 0)));
    return QJsonDocument::fromJson(line.trimmed()).object();
}

Stop stop(const QString &dataDir) {
    const Fd file(::open(lockPath(dataDir).constData(), O_RDWR | O_CLOEXEC));
    const pid_t pid = lockHolder(file.fd);
    if (pid == 0)
        return Stop::NotRunning;
    const Fd process(int(::syscall(SYS_pidfd_open, pid, 0)));
    if (lockHolder(file.fd) != pid)
        return Stop::Stopped; // just now; the id may be another's
    if (process.fd < 0)
        return Stop::Failed;
    ::syscall(SYS_pidfd_send_signal, process.fd, SIGTERM, nullptr, 0);
    return ready(process.fd, kStopMs) ? Stop::Stopped : Stop::Failed;
}

} // namespace chitra::indexafterclose
