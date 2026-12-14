#include "cli.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>

#include <cstdio>
#include <cstring>

namespace cli {

static bool isQtGuiFlag(const char *arg) {
    static const char *const kQtFlags[] = {
        "-platform", "-platformpluginpath", "-platformtheme", "-plugin",
        "-qmljsdebugger", "-qwindowgeometry", "-qwindowicon", "-qwindowtitle",
        "-reverse", "-session", "-display", "-style", "--style", "--platform",
    };
    for (const char *flag : kQtFlags) {
        if (std::strcmp(arg, flag) == 0)
            return true;
    }
    return false;
}

bool isCliInvocation(int argc, char *argv[]) {
    if (argc < 2)
        return false;
    const char *cmd = argv[1];
    if (std::strcmp(cmd, "probe") == 0
        || std::strcmp(cmd, "--help") == 0
        || std::strcmp(cmd, "-h") == 0
        || std::strcmp(cmd, "--version") == 0
        || std::strcmp(cmd, "-v") == 0) {
        return true;
    }
    // Reject unknown flags on stderr rather than silently ignoring them and opening the GUI.
    return cmd[0] == '-' && !isQtGuiFlag(cmd);
}

QString findSyncExecutable(const QString &appDir) {
    if (const QString envBin = qEnvironmentVariable("CHITRA_SYNC_BIN"); !envBin.isEmpty()) {
        const QFileInfo info(envBin);
        if (info.isFile() && info.isExecutable())
            return info.absoluteFilePath();
    }

    const QStringList candidates = {
        QDir(appDir).filePath("chitra-sync"),
        QDir(appDir).filePath("../lib/chitra/sync/.venv/bin/chitra-sync"),
        QDir(appDir).filePath("../sync/.venv/bin/chitra-sync"),
        QDir(appDir).filePath("../../sync/.venv/bin/chitra-sync"),
        QStringLiteral("/usr/lib/chitra/sync/.venv/bin/chitra-sync"),
    };
    for (const QString &path : candidates) {
        const QFileInfo info(path);
        if (info.isFile() && info.isExecutable())
            return info.absoluteFilePath();
    }

    return QStandardPaths::findExecutable("chitra-sync");
}

const char *localFoldersDisabledMessage() {
    return "chitra: local folders are an experimental feature and are turned off, so the folder\n"
           "argument is ignored and your iCloud Photos library opens instead. To enable them, run\n"
           "with CHITRA_EXPERIMENTAL_LOCAL_FOLDERS=1, or add this to ~/.local/share/chitra/settings.ini:\n"
           "  [experimental]\n"
           "  local_folders=true\n";
}

static void printUsage() {
    std::printf(
        "chitra " CHITRA_VERSION " — Unofficial iCloud Photos client for Linux\n"
        "\n"
        "Usage:\n"
        "  chitra                     Open the Chitra window\n"
        "  chitra probe [options]     Verify Apple ID login, 2FA, ADP status, and CloudKit Photos access\n"
        "  chitra --help              Show this help\n"
        "  chitra --version           Show version\n"
        "\n"
        "Probe options:\n"
        "  --apple-id <email>         Apple ID email (lowercase)\n"
        "  --recheck                  Verify cached session reuse without prompting for password\n"
        "  --samples <n>              Number of newest items to inspect (default: 5)\n"
        "  --json                     Emit redacted JSON report\n"
    );
}

int run(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    app.setApplicationName("chitra");
    app.setApplicationVersion(QStringLiteral(CHITRA_VERSION));

    const QStringList args = app.arguments();
    const QString cmd = args.value(1);

    if (cmd == "--help" || cmd == "-h") {
        printUsage();
        return 0;
    }
    if (cmd == "--version" || cmd == "-v") {
        const QString commit = QStringLiteral(CHITRA_GIT_COMMIT);
        if (!commit.isEmpty())
            std::printf("chitra %s (%s)\n", qPrintable(app.applicationVersion()), qPrintable(commit));
        else
            std::printf("chitra %s\n", qPrintable(app.applicationVersion()));
        return 0;
    }

    if (cmd == "probe") {
        const QString syncBin = findSyncExecutable(app.applicationDirPath());
        if (syncBin.isEmpty()) {
            std::fprintf(
                stderr,
                "chitra: could not find 'chitra-sync' sidecar.\n"
                "Reinstall Chitra, set CHITRA_SYNC_BIN, or run `uv sync` inside sync/.\n"
            );
            return 1;
        }

        QProcess proc;
        proc.setProcessChannelMode(QProcess::ForwardedChannels);
        proc.setInputChannelMode(QProcess::ForwardedInputChannel);
        proc.start(syncBin, args.mid(1));
        if (!proc.waitForStarted()) {
            std::fprintf(stderr, "chitra: failed to start %s\n", qPrintable(syncBin));
            return 1;
        }
        proc.waitForFinished(-1);
        return proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : 1;
    }

    std::fprintf(stderr, "chitra: unknown option '%s'\n\n", qPrintable(cmd));
    printUsage();
    return 2;
}

} // namespace cli
