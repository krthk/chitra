#include "cli.h"

#include "buildinfo.h"
#include "clicatalog.h"
#include "climcp.h"
#include "config.h"
#include "indexafterclose.h"
#include "singleinstance.h"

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
    if (isCatalogCommand(QString::fromLocal8Bit(cmd))
        || std::strcmp(cmd, "probe") == 0
        || std::strcmp(cmd, "config") == 0
        || std::strcmp(cmd, "mcp") == 0
        || std::strcmp(cmd, "index-after-close") == 0
        || std::strcmp(cmd, "--help") == 0
        || std::strcmp(cmd, "-h") == 0
        || std::strcmp(cmd, "--version") == 0
        || std::strcmp(cmd, "-v") == 0) {
        return true;
    }
    if (std::strcmp(cmd, "--demo") == 0 || std::strcmp(cmd, "--sign-in") == 0)
        return false;
    // The window opens for its own flags, URLs and files that exist. Anything else is a mistake to report on
    // stderr: opening the window would hide it, and abort where there is no display (#674).
    if (cmd[0] == '-')
        return !isQtGuiFlag(cmd);
    return cmd[0] != '\0' && chitra::urisFromArguments({QString::fromLocal8Bit(cmd)}, QDir::currentPath()).isEmpty();
}

QString findSyncExecutable(const QString &appDir) {
    if (const QString envBin = qEnvironmentVariable("CHITRA_SYNC_BIN"); !envBin.isEmpty()) {
        const QFileInfo info(envBin);
        if (info.isFile() && info.isExecutable())
            return info.absoluteFilePath();
    }

    if (!appDir.isEmpty()) {
        const QDir app(appDir);
        for (const char *path : {"chitra-sync", "../lib/chitra/sync/.venv/bin/chitra-sync"}) {
            const QFileInfo info(app, QLatin1String(path));
            if (info.isFile() && info.isExecutable())
                return QDir::cleanPath(info.absoluteFilePath());
        }
        QString dir = QDir::cleanPath(app.absolutePath());
        while (!dir.isEmpty()) {
            const QFileInfo info(QDir(dir), QStringLiteral("sync/.venv/bin/chitra-sync"));
            if (info.isFile() && info.isExecutable())
                return QDir::cleanPath(info.absoluteFilePath());
            const QString parent = QFileInfo(dir).path();
            if (parent == dir)
                break;
            dir = parent;
        }
    }
    const QFileInfo installed(QStringLiteral("/usr/lib/chitra/sync/.venv/bin/chitra-sync"));
    if (installed.isFile() && installed.isExecutable())
        return installed.absoluteFilePath();

    return QStandardPaths::findExecutable("chitra-sync");
}

static void printUsage(std::FILE *out) {
    std::fprintf(out,
        "chitra " CHITRA_VERSION " — Unofficial iCloud Photos client for Linux\n"
        "\n"
        "Usage:\n"
        "  chitra                     Open the Chitra window\n"
        "  chitra --demo              Explore a sample library without signing in (nothing is kept)\n"
        "  chitra --sign-in           Open the window at the iCloud sign-in dialog\n"
        "  chitra probe [options]     Verify Apple ID login, 2FA, ADP status, and CloudKit Photos access\n"
        "  chitra config --print-defaults\n"
        "                             Print a commented config.toml with every setting at its default\n"
        "  chitra --help              Show this help\n"
        "  chitra --version           Show version\n"
        "\n"
        "Read the photo library (no window; `--help` after each lists its options):\n"
        "  chitra search [filters]    List photos and videos, newest first\n"
        "  chitra info <id>...        Show everything known about photos\n"
        "  chitra albums              List albums and folders\n"
        "  chitra people              List the people named in iCloud Photos\n"
        "  chitra stats --by camera|lens|year|month|day|kind|country|state|place|person\n"
        "                             Count photos by group\n"
        "  chitra search --text \"<description>\" | --like <id>\n"
        "                             Find photos by what they show, best match first (needs the index)\n"
        "  chitra search --ocr \"<words>\"\n"
        "                             Find photos by the text in them, best match first (needs the index)\n"
        "  Add --json for machine-readable output. Hidden and deleted photos are never listed.\n"
        "\n"
        "  When the last sync is more than 5 minutes ago, they start one, and answer without waiting for it.\n"
        "  chitra sync                Bring the library up to date with iCloud, and wait for it\n"
        "\n"
        "Index what photos show and the text in them, for `search --text`, `--like` and `--ocr`:\n"
        "  chitra index               Add new photos to the index (the first run downloads models, 795 MB)\n"
        "  chitra index --fetch       Then download larger images, to read their text\n"
        "  chitra index --fetch-thumbnails\n"
        "                             Then have it download thumbnails where only a preview is here, for faces and sharper search\n"
        "  chitra index status        Show how much is indexed\n"
        "\n"
        "Get photos out of the library:\n"
        "  chitra export <id>... --to <dir>\n"
        "                             Copy photo files to a folder, downloading those that aren't here\n"
        "  chitra show <id>           Show a photo in the Chitra window\n"
        "\n"
        "Propose a change (you confirm it in the Chitra window; nothing is written before that):\n"
        "  chitra propose album \"<title>\" <id>...\n"
        "                             Create an iCloud album with these photos\n"
        "\n"
        "After the window has closed, a sync, uploads, posts to a Shared Album and indexing finish in the background:\n"
        "  chitra status              Show what is running, and what waits for you\n"
        "  chitra stop                Stop it; Chitra continues from there the next time it starts,\n"
        "                             except a post to a Shared Album: check the album before posting again\n"
        "\n"
        "Use the library from an AI agent (Model Context Protocol):\n"
        "  chitra mcp --setup         Register Chitra with Claude Code and Codex\n"
        "  chitra mcp                 The server itself, on standard input and output\n"
        "  chitra mcp --read-only     The same, without the tools that export, show or propose anything\n"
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
        printUsage(stdout);
        return 0;
    }
    if (cmd == "--version" || cmd == "-v") {
        std::printf("chitra %s\n", qPrintable(chitra::buildVersion()));
        return 0;
    }

    if (isCatalogCommand(cmd))
        return runCatalogCommand(args);

    if (cmd == "mcp")
        return runMcp(args);

    if (cmd == "index-after-close") // the app's own, as it quits
        return chitra::indexafterclose::run(args);

    if (cmd == "config") {
        if (args.size() == 3 && args.at(2) == "--print-defaults") {
            std::fputs(chitra::config::defaultsText().toUtf8().constData(), stdout);
            return 0;
        }
        std::fprintf(stderr, "chitra: usage: chitra config --print-defaults\n");
        return 2;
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

    if (cmd.startsWith(u'-'))
        std::fprintf(stderr, "chitra: unknown option '%s'\n\n", qPrintable(cmd));
    else
        std::fprintf(stderr, "chitra: '%s' is not a command, and there is no such file\n\n", qPrintable(cmd));
    printUsage(stderr);
    return 2;
}

} // namespace cli
