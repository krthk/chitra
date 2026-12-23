#include "indexworker.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>

#include <csignal>

#include <sys/prctl.h>
#include <unistd.h>

namespace chitra::indexworker {

namespace {
constexpr int kCancelled = 130; // the worker's own exit code for it
}

Command command(const QStringList &arguments, const QString &dataDir, const QString &cacheDir, bool offline) {
    Command out;
    // The whole command, for tests: they have no uv, and use a stand-in for the model.
    QStringList parts = QProcess::splitCommand(qEnvironmentVariable("CHITRA_INDEX_WORKER"));
    if (parts.isEmpty()) {
        QString script;
        for (const char *path : {"../share/chitra/index/chitra_index.py", "../stage/share/chitra/index/chitra_index.py",
                                 "../share/index/chitra_index.py", "../../share/index/chitra_index.py",
                                 "/usr/share/chitra/index/chitra_index.py"}) {
            const QFileInfo file(QDir(QCoreApplication::applicationDirPath()), QLatin1String(path));
            if (file.isFile()) {
                script = QDir::cleanPath(file.absoluteFilePath());
                break;
            }
        }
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

void prepare(QProcess &worker, const Command &command) {
    worker.setProgram(command.program);
    worker.setArguments(command.arguments);
    worker.setStandardInputFile(QProcess::nullDevice());
    worker.setChildProcessModifier([parent = getpid()] {
        // Ctrl+C reaches only the command that started this, which passes it on once: a second
        // signal could interrupt the worker while it stops. If that command is killed, the worker
        // stops too, also when that happened before the request for the signal was in place.
        setsid();
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent)
            _exit(kCancelled);
    });
}

bool hasIndex(const QString &dataDir) {
    return QFileInfo::exists(QDir(dataDir).filePath(QStringLiteral("index.db")));
}

} // namespace chitra::indexworker
