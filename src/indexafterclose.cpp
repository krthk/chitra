#include "indexafterclose.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QProcess>
#include <QSettings>
#include <QSocketNotifier>

#include <csignal>
#include <cstdio>
#include <memory>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "autoindex.h"
#include "cachepass.h"
#include "indexjob.h"
#include "processfd.h"
#include "processlock.h"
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
    QProcess process;
    process.setProgram(program.first());
    process.setArguments(program.mid(1) << QStringLiteral("index-after-close"));
    process.setWorkingDirectory(QDir::rootPath());
    // Whoever reads the app's output isn't kept waiting for this.
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(QProcess::nullDevice());
    process.setStandardErrorFile(QProcess::nullDevice());
    // Its standard output is a socket on which it says that it holds the lock.
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
        return;
    const Fd here(pair[0]);
    Fd there(pair[1]);
    process.setChildProcessModifier([fd = there.fd] { ::dup2(fd, STDOUT_FILENO); });
    if (!process.startDetached()) {
        std::fprintf(stderr, "chitra: could not start %s\n", qPrintable(process.program()));
        return;
    }
    there = Fd();
    ready(here.fd, kStartMs); // or that it has ended
}

void startAfterSync(const Backend::Options &options) {
    const std::optional<config::Values> config = allowed(options);
    if (!config || !options.startIndexAfterClose)
        return;
    // The app looks for itself after a sync. Either may be missing: the session bus, or the app's connection.
    if (SingleInstance::isRunning() || syncserver::report(options.dataDir).value_or(QJsonObject()).value(QStringLiteral("app")).toBool())
        return;
    const AutoIndex::Look look = AutoIndex::look({options.dataDir, options.cacheDir, false}, options.powerSupplies);
    // Never before the user was told what the first run downloads: the notice is the window's.
    if (look.photos && look.introduced && !look.battery && !(look.settled && look.waitingFor.isEmpty()))
        options.startIndexAfterClose();
}

int run() {
    QCoreApplication *const app = QCoreApplication::instance(); // qApp says it is a QGuiApplication
    const Backend::Options options = Backend::defaultOptions();
    const std::optional<config::Values> config = allowed(options);
    if (!config || ::pipe2(g_stopPipe, O_CLOEXEC | O_NONBLOCK) != 0)
        return 0;
    // Before the lock: whoever sees that may send the signal.
    std::signal(SIGTERM, askedToStop);
    std::signal(SIGINT, askedToStop);
    // Held until this process ends. Not opened again here: closing that would give the lock up.
    const int lock = ::open(lockPath(options.dataDir).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (!takeLock(lock) || ::ftruncate(lock, 0) != 0)
        return 0;
    // Of this run only: a few lines.
    if (const Fd log(::open(inData(options.dataDir, "index-after-close.log").constData(),
                            O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)); log.fd >= 0)
        ::dup2(log.fd, STDERR_FILENO);
    ::send(STDOUT_FILENO, "", 1, MSG_NOSIGNAL); // to start()
    ::dup2(STDERR_FILENO, STDOUT_FILENO);
    const auto say = [](const QString &line) { std::fprintf(stderr, "%s\n", qPrintable(line)); };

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
    QObject::connect(&stopped, &QSocketNotifier::activated, app, &QCoreApplication::quit);
    index->setMode(config->value(QStringLiteral("search.index")).toString());
    if (!index->isBusy())
        return 0;
    QObject::connect(index.get(), &AutoIndex::changed, app, [&index] {
        if (!index->isBusy())
            QCoreApplication::quit();
    });
    QCoreApplication::exec();
    if (!index->failure().isEmpty())
        say(index->failure());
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
