#include "indexworker.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>

#include <csignal>

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace chitra::indexworker {

namespace {
constexpr int kCancelled = 130; // the worker's own exit code for it
constexpr int kIdleNice = 19;
}

QString findScript(const QString &appDir) {
    const QString baseDir = !appDir.isEmpty() ? appDir : QCoreApplication::applicationDirPath();
    if (!baseDir.isEmpty()) {
        const QDir app(baseDir);
        for (const char *path : {"../share/chitra/index/chitra_index.py",
                                 "../stage/share/chitra/index/chitra_index.py"}) {
            const QFileInfo file(app, QLatin1String(path));
            if (file.isFile())
                return QDir::cleanPath(file.absoluteFilePath());
        }
        // Source checkout: works at any build-tree depth (build/, build/qa-pr/, build/container/qa-pr/, …).
        QString dir = QDir::cleanPath(app.absolutePath());
        while (!dir.isEmpty()) {
            const QFileInfo file(QDir(dir), QStringLiteral("share/index/chitra_index.py"));
            if (file.isFile())
                return QDir::cleanPath(file.absoluteFilePath());
            const QString parent = QFileInfo(dir).path();
            if (parent == dir)
                break;
            dir = parent;
        }
    }
    const QFileInfo installed(QStringLiteral("/usr/share/chitra/index/chitra_index.py"));
    return installed.isFile() ? installed.absoluteFilePath() : QString();
}

Command command(const QStringList &arguments, const QString &dataDir, const QString &cacheDir, bool offline) {
    Command out;
    // The whole command, for tests: they have no uv, and use a stand-in for the model.
    QStringList parts = QProcess::splitCommand(qEnvironmentVariable("CHITRA_INDEX_WORKER"));
    if (parts.isEmpty()) {
        const QString script = findScript();
        if (script.isEmpty()) {
            out.problem = Command::Problem::NoScript;
            return out;
        }
        const QString uv = QStandardPaths::findExecutable(QStringLiteral("uv"));
        if (uv.isEmpty()) {
            out.problem = Command::Problem::NoUv;
            return out;
        }
        parts = {uv, QStringLiteral("run"), QStringLiteral("--script"), script};
        if (offline)
            parts.insert(2, QStringLiteral("--offline"));
    }
    parts << arguments << QStringLiteral("--data-dir") << dataDir << QStringLiteral("--cache-dir") << cacheDir;
    out.program = parts.takeFirst();
    out.arguments = parts;
    return out;
}

void prepare(QProcess &worker, const Command &command, bool background) {
    worker.setProgram(command.program);
    worker.setArguments(command.arguments);
    worker.setStandardInputFile(QProcess::nullDevice());
    background |= getpriority(PRIO_PROCESS, 0) == kIdleNice;
    worker.setChildProcessModifier([parent = getpid(), background] {
        // Ctrl+C reaches only the command that started this, which passes it on once: a second
        // signal could interrupt the worker while it stops. If that command is killed, the worker
        // stops too, also when that happened before the request for the signal was in place.
        setsid();
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent)
            _exit(kCancelled);
        if (background) {
            setpriority(PRIO_PROCESS, 0, kIdleNice);
            syscall(SYS_ioprio_set, /*IOPRIO_WHO_PROCESS*/ 1, 0, /*IOPRIO_CLASS_IDLE*/ 3 << 13);
            // The kernel shares the CPU between sessions first (autogroup), and this is a new one:
            // the niceness of its processes counts only among themselves.
            if (const int group = open("/proc/self/autogroup", O_WRONLY | O_CLOEXEC); group >= 0) {
                [[maybe_unused]] const ssize_t written = write(group, "19", 2);
                close(group);
            }
        }
    });
#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
    // Without copying this process's page tables first: starting takes the GUI thread 0.1 ms.
    QProcess::UnixProcessParameters how = worker.unixProcessParameters();
    how.flags |= QProcess::UnixProcessFlag::UseVFork;
    worker.setUnixProcessParameters(how);
#endif
}

void kill(QProcess &worker) {
    const auto killAll = [&worker] {
        if (const qint64 pid = worker.processId(); pid > 0)
            ::kill(pid_t(-pid), SIGKILL); // the group prepare() made with setsid()
    };
    if (worker.state() == QProcess::Starting)
        QObject::connect(&worker, &QProcess::started, &worker, killAll);
    else
        killAll();
}

void stop(QProcess &worker) {
    if (worker.state() == QProcess::Starting)
        QObject::connect(&worker, &QProcess::started, &worker, &QProcess::terminate);
    else
        worker.terminate();
}

bool hasIndex(const QString &dataDir) {
    return QFileInfo::exists(QDir(dataDir).filePath(QStringLiteral("index.db")));
}

} // namespace chitra::indexworker
