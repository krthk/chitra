// `chitra status` and `chitra stop` (#620): what goes on after the window has closed. Neither
// starts anything.

#include "clicatalog.h"

#include <QCommandLineParser>
#include <QDir>
#include <QJsonDocument>
#include <QSettings>

#include <sqlite3.h>

#include "autoindex.h"
#include "backendoptions.h"
#include "catalogdb.h"
#include "catalogdb.h"
#include "config.h"
#include "indexafterclose.h"
#include "singleinstance.h"
#include "syncserver.h"

namespace cli {

namespace {

namespace syncserver = chitra::syncserver;

int count(const chitra::CatalogDb &db, const char *sql) {
    sqlite3_stmt *stmt = nullptr;
    int found = 0;
    if (sqlite3_prepare_v2(db.handle(), sql, -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
        found = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return found;
}

// With every key, whatever the server said, if there is one.
QJsonObject step(const QJsonObject &given) {
    return {{QStringLiteral("phase"), given.value(QStringLiteral("phase")).toString()},
            {QStringLiteral("done"), given.value(QStringLiteral("done")).toInt()},
            {QStringLiteral("total"), given.value(QStringLiteral("total")).toInt()}};
}

QString progress(const QJsonObject &step) {
    const int total = step.value(QStringLiteral("total")).toInt();
    return total > 0 ? QStringLiteral(" (%1 of %2)").arg(step.value(QStringLiteral("done")).toInt()).arg(total) : QString();
}

QString items(int n, const char *one) {
    return QStringLiteral("%1 %2%3").arg(n).arg(QLatin1String(one), n == 1 ? QString() : QStringLiteral("s"));
}

void print(const QJsonObject &status) {
    const auto on = [&status](const char *key) { return status.value(QLatin1String(key)).toBool(); };
    const QJsonObject sync = status.value(QStringLiteral("sync")).toObject();
    const QJsonObject uploads = status.value(QStringLiteral("uploads")).toObject();
    const QJsonArray waiting = status.value(QStringLiteral("waiting_for")).toArray();
    const int left = uploads.value(QStringLiteral("left")).toInt(), failed = uploads.value(QStringLiteral("failed")).toInt();
    const int held = status.value(QStringLiteral("held_deletions")).toInt();

    if (on("window"))
        out(on("working") ? QStringLiteral("Chitra is open, and at work.") : QStringLiteral("Chitra is open."));
    else
        out(on("working") ? QStringLiteral("The Chitra window is closed. Work continues; `chitra stop` stops it.")
                          : QStringLiteral("The Chitra window is closed, and nothing is running."));
    if (sync.value(QStringLiteral("running")).toBool()) {
        const QJsonObject pass = sync.value(QStringLiteral("pass")).toObject();
        const QString name = pass.value(QStringLiteral("phase")).toString();
        if (name.isEmpty())
            out(QStringLiteral("  Syncing with iCloud") + progress(sync));
        else
            out(QStringLiteral("  Reading %1 from iCloud").arg(QString(name).replace(QLatin1Char('_'), QLatin1Char(' ')))
                + progress(pass));
    }
    if (left > 0)
        out(QStringLiteral("  %1: %2 left").arg(uploads.value(QStringLiteral("running")).toBool()
                                                     ? QStringLiteral("Uploading") : QStringLiteral("Uploads waiting"),
                                                 items(left, "file")));
    if (on("posting"))
        out(QStringLiteral("  Posting to a Shared Album"));
    const QJsonObject index = status.value(QStringLiteral("index")).toObject();
    const QString indexWaits = index.value(QStringLiteral("waiting_for")).toString();
    if (index.value(QStringLiteral("running")).toBool()) {
        const QString phase = index.value(QStringLiteral("phase")).toString();
        out(QStringLiteral("  Indexing") + (phase == QLatin1String("images")  ? QStringLiteral(": photos")
                                                        : phase == QLatin1String("text")  ? QStringLiteral(": reading text in photos")
                                                        : phase == QLatin1String("faces") ? QStringLiteral(": finding faces")
                                                        : phase == QLatin1String("fetch") ? QStringLiteral(": downloading photos")
                                                                                          : QString()) + progress(index));
    } else if (indexWaits == QLatin1String("sync")) {
        out(QStringLiteral("  Indexing waits for the sync to end."));
    } else if (indexWaits == QLatin1String("battery")) {
        out(QStringLiteral("  Indexing paused, battery is low. Plug in, and open Chitra."));
    } else if (indexWaits == QLatin1String("app")) {
        out(QStringLiteral("  Some photos may not be indexed yet. Open Chitra to continue."));
    } else if (indexWaits == QLatin1String("offline")) {
        out(QStringLiteral("  Indexing paused while offline. Open Chitra to continue."));
    } else if (indexWaits == QLatin1String("room")) {
        out(QStringLiteral("  Indexing paused, cache is full. Raise the cache limit in Preferences."));
    } else if (indexWaits == QLatin1String("setting")) {
        out(QStringLiteral("  Some photos aren't indexed. Automatic downloads are off (search.index)."));
    } else if (indexWaits == QLatin1String("downloads")) {
        out(QStringLiteral("  Some photos aren't indexed yet. Open Chitra to try again."));
    }
    if (failed > 0)
        out(QStringLiteral("  %1 failed. Retry or discard in Chitra.").arg(items(failed, "upload")));
    if (waiting.contains(QStringLiteral("sign_in")))
        out(QStringLiteral("  iCloud needs you to sign in. Open Chitra."));
    if (held > 0)
        out(QStringLiteral("  %1 from iCloud held until you confirm. Open Chitra.").arg(items(held, "deletion")));
    if (sync.value(QStringLiteral("paused")).toBool())
        out(QStringLiteral("  Sync is paused. Press Shift+R in Chitra to resume."));
    out(on("after_close") ? QStringLiteral("Work continues after the window closes (icloud.work_after_close).")
                          : QStringLiteral("Work ends with the window (icloud.work_after_close is off)."));
}

// What goes on without the window. While it is open, its own index is in its iCloud menu.
QJsonObject indexStatus(const chitra::BackendOptions &paths, const chitra::config::Values &config, bool window, bool readable) {
    std::optional<QJsonObject> running = chitra::indexafterclose::report(paths.dataDir);
    QString waiting;
    if (running && running->value(QStringLiteral("phase")).toString() == QLatin1String("sync")) { // it only waits (#759)
        running.reset();
        waiting = QStringLiteral("sync");
    }
    QJsonObject index = step(running.value_or(QJsonObject()));
    index.insert(QStringLiteral("running"), running.has_value());
    if (!running && waiting.isEmpty() && !window && readable)
        waiting = chitra::AutoIndex::waitingFor(chitra::AutoIndex::look({paths.dataDir, paths.cacheDir, false}, paths.powerSupplies),
                                                config.value(QStringLiteral("search.index")).toString());
    index.insert(QStringLiteral("waiting_for"), waiting);
    return index;
}

int status(bool json) {
    const chitra::BackendOptions paths = chitra::defaultBackendOptions();
    const QDir data(paths.dataDir);
    // Opened first, so the server is asked after anything this may do (#704): an older catalog is upgraded only
    // with nothing else at work, and an upgrade that failed is an error.
    chitra::CatalogDb db(data.filePath(QStringLiteral("catalog.db")));
    QString error;
    const bool opened = db.upgradeAndOpenReadOnly(&error, [&] { return chitra::whatElseUsesTheLibrary(paths.dataDir); });
    if (!opened && db.migrationOutcome().status == chitra::MigrationOutcome::Status::Failed
        && !db.migrationOutcome().error.isEmpty())
        return runtimeError(error);
    // The server before the catalog's counts: what it finishes meanwhile is then missing from them, not in both.
    const std::optional<QJsonObject> answer = syncserver::report(paths.dataDir);
    const QJsonObject server = answer.value_or(QJsonObject());
    if (!opened) {
        if (!answer)
            return runtimeError(error);
        note(error);
    }
    const bool counted = db.isOpen();
    const int left = counted ? count(db, "SELECT COUNT(*) FROM upload_queue WHERE state <> 'failed'") : 0;
    const int failed = counted ? count(db, "SELECT COUNT(*) FROM upload_queue WHERE state = 'failed'") : 0;
    const int held = counted ? count(db, "SELECT COUNT(*) FROM pending_deletions WHERE held = 1") : 0;

    const QJsonObject told = server.value(QStringLiteral("sync")).toObject();
    QJsonObject sync = step(told);
    sync.insert(QStringLiteral("running"), told.value(QStringLiteral("running")).toBool());
    sync.insert(QStringLiteral("pass"), step(server.value(QStringLiteral("background")).toObject()));
    sync.insert(QStringLiteral("paused"), QSettings(data.filePath(QStringLiteral("settings.ini")), QSettings::IniFormat)
                                              .value(QStringLiteral("icloud/sync_paused"), false).toBool());
    const bool uploading = left > 0 && server.value(QStringLiteral("uploading")).toBool();
    const bool posting = server.value(QStringLiteral("posting")).toBool();
    QJsonArray waiting;
    if (data.exists(QStringLiteral("sign-in-needed")))
        waiting << QStringLiteral("sign_in");
    if (held > 0)
        waiting << QStringLiteral("deletions");
    const bool window = server.value(QStringLiteral("app")).toBool() || chitra::SingleInstance::isRunning();
    const chitra::config::Values config = chitra::config::resolve(chitra::config::readText(paths.configPath));
    const QJsonObject index = indexStatus(paths, config, window, counted);
    const QJsonObject status{
        {QStringLiteral("window"), window},
        {QStringLiteral("working"), sync.value(QStringLiteral("running")).toBool() || uploading || posting
                                        || index.value(QStringLiteral("running")).toBool()},
        {QStringLiteral("after_close"), config.value(QStringLiteral("icloud.work_after_close")).toBool()},
        {QStringLiteral("sync"), sync},
        {QStringLiteral("uploads"), QJsonObject{{QStringLiteral("running"), uploading}, {QStringLiteral("left"), left},
                                                {QStringLiteral("failed"), failed}}},
        {QStringLiteral("posting"), posting},
        {QStringLiteral("index"), index},
        {QStringLiteral("held_deletions"), held},
        {QStringLiteral("waiting_for"), waiting},
    };
    if (json)
        out(QString::fromUtf8(QJsonDocument(status).toJson(QJsonDocument::Compact)));
    else
        print(status);
    return 0;
}

int stop() {
    using chitra::indexafterclose::Stop;
    const QString dataDir = chitra::defaultBackendOptions().dataDir;
    const Stop index = chitra::indexafterclose::stop(dataDir); // first: it has the server download
    if (index == Stop::Failed)
        return runtimeError(QStringLiteral("could not stop indexing: it is still running"));
    switch (syncserver::stop(dataDir)) {
    case syncserver::Stop::NotRunning:
        if (index == Stop::Stopped)
            break;
        out(QStringLiteral("Nothing is going on."));
        return 0;
    case syncserver::Stop::Stopped:
        break;
    case syncserver::Stop::AppOpen:
        return runtimeError(QStringLiteral("Chitra is open, so nothing was stopped. Press Shift+R in its window to pause syncing."));
    case syncserver::Stop::Failed:
        return runtimeError(QStringLiteral("could not stop chitra-sync: it is still running"));
    }
    out(QStringLiteral("Stopped. Chitra continues from there the next time it starts."));
    return 0;
}

} // namespace

int runStatus(const QStringList &args) {
    const QString command = args.value(1);
    const bool isStatus = command == QLatin1String("status");
    QCommandLineParser parser;
    parser.addOption(QCommandLineOption(QStringLiteral("help")));
    if (isStatus)
        parser.addOption(QCommandLineOption(QStringLiteral("json")));
    QStringList rest = args;
    rest.removeAt(1);
    if (!parser.parse(rest))
        return usageError(command, parser.errorText());
    if (parser.isSet(QStringLiteral("help"))) {
        out(isStatus ? QStringLiteral("Usage: chitra status [--json]\n\n"
                                      "Shows whether a sync, uploads, posts to a Shared Album or indexing are still running after the window has closed,\n"
                                      "and what waits for you. Starts nothing.")
                     : QStringLiteral("Usage: chitra stop\n\n"
                                      "Stops what is still running after the Chitra window has closed. Chitra continues from there\n"
                                      "the next time it starts, except a post to a Shared Album: check the album before posting\n"
                                      "again. Changes nothing while the window is open."));
        return 0;
    }
    if (!parser.positionalArguments().isEmpty())
        return usageError(command, QStringLiteral("unexpected argument \"%1\"").arg(parser.positionalArguments().first()));
    return isStatus ? status(parser.isSet(QStringLiteral("json"))) : stop();
}

} // namespace cli
