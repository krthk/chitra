#include "backendoptions.h"

#include "cli.h"
#include "demo.h"
#include "handout.h"
#include "indexafterclose.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QStandardPaths>

namespace chitra {

BackendOptions defaultBackendOptions() {
    BackendOptions opts;
    const QString dataBase = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    const QString cacheBase = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    opts.dataDir = QDir(dataBase).filePath(QStringLiteral("chitra"));
    opts.cacheDir = QDir(cacheBase).filePath(QStringLiteral("chitra"));
    opts.sessionDir = QDir(opts.dataDir).filePath(QStringLiteral("icloud-session"));
    opts.syncExecutable = cli::findSyncExecutable(QCoreApplication::applicationDirPath());
    opts.autoStartICloud = qEnvironmentVariable("CHITRA_OFFLINE") != QLatin1String("1");
    opts.configPath = QDir(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation))
                          .filePath(QStringLiteral("chitra/config.toml"));
    opts.sampleLibrary = demo::findSampleLibrary(QCoreApplication::applicationDirPath());
    opts.portalService = QStringLiteral("org.freedesktop.portal.Desktop");
    opts.handoutDir = handout::defaultRoot();
    opts.program = {QCoreApplication::applicationFilePath()};
    // It downloads: never in a run that is to stay off the network (QA), nor in the bench below.
    opts.autoIndex = opts.autoStartICloud;
    opts.reader = opts.autoStartICloud ? BackendOptions::Reader::Get : BackendOptions::Reader::Ask;
    opts.nameTowns = true;
    // The bench harness must never start the sidecar, so never touches the network.
    if (qEnvironmentVariableIsSet("CHITRA_BENCH")) {
        opts.syncExecutable.clear();
        opts.autoStartICloud = false;
        opts.autoIndex = false;
        opts.reader = BackendOptions::Reader::Never;
    }
    if (opts.autoIndex)
        opts.startIndexAfterClose = [program = opts.program] { indexafterclose::start(program); };
    // A stand-in, for tests with real processes.
    if (const QString supplies = qEnvironmentVariable("CHITRA_POWER_SUPPLIES"); !supplies.isEmpty())
        opts.powerSupplies = supplies;
    return opts;
}

void copyBytesAtomically(const QString &srcPath, const QString &destPath, QString *errorOut) {
    QFile in(srcPath);
    if (!in.open(QIODevice::ReadOnly)) {
        if (errorOut)
            *errorOut = in.errorString();
        return;
    }

    QSaveFile out(destPath);
    out.setDirectWriteFallback(false);
    if (!out.open(QIODevice::WriteOnly)) {
        if (errorOut)
            *errorOut = out.errorString();
        return;
    }

    constexpr qint64 kChunk = 256 * 1024;
    while (!in.atEnd()) {
        const QByteArray chunk = in.read(kChunk);
        if (chunk.isEmpty()) {
            if (in.error() != QFileDevice::NoError) {
                out.cancelWriting();
                if (errorOut)
                    *errorOut = in.errorString();
                return;
            }
            break;
        }
        if (out.write(chunk) != chunk.size()) {
            out.cancelWriting();
            if (errorOut)
                *errorOut = out.errorString();
            return;
        }
    }

    if (!out.commit() && errorOut)
        *errorOut = out.errorString();
}

} // namespace chitra
