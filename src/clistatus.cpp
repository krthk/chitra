// `chitra status` and `chitra stop` (#620): what goes on after the window has closed. Neither
// starts anything.

#include "clicatalog.h"

#include <QCommandLineParser>
#include <QDir>
#include <QJsonDocument>
#include <QSettings>

#include <sqlite3.h>

#include "backend.h"
#include "catalogdb.h"
#include "config.h"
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
        out(on("working") ? QStringLiteral("The Chitra window is closed. Work goes on; `chitra stop` ends it.")
                          : QStringLiteral("The Chitra window is closed, and nothing is going on."));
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
    if (failed > 0)
        out(QStringLiteral("  %1 failed. Retry or discard in Chitra.").arg(items(failed, "upload")));
    if (waiting.contains(QStringLiteral("sign_in")))
        out(QStringLiteral("  iCloud needs you to sign in. Open Chitra."));
    if (held > 0)
        out(QStringLiteral("  %1 from iCloud held until you confirm. Open Chitra.").arg(items(held, "deletion")));
    if (sync.value(QStringLiteral("paused")).toBool())
        out(QStringLiteral("  Library updates are paused. Shift+R in Chitra resumes them."));
    out(on("after_close") ? QStringLiteral("Work goes on after the window closes (icloud.work_after_close).")
                          : QStringLiteral("Work ends with the window (icloud.work_after_close is off)."));
}

int status(bool json) {
    const chitra::Backend::Options paths = chitra::Backend::defaultOptions();
    const QDir data(paths.dataDir);
    // The server first: what it finishes meanwhile is then missing from the catalog's counts, not in both.
    const std::optional<QJsonObject> answer = syncserver::report(paths.dataDir);
    const QJsonObject server = answer.value_or(QJsonObject());

    chitra::CatalogDb db(data.filePath(QStringLiteral("catalog.db")));
    QString error;
    if (!db.openReadOnly(&error)) {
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
    QJsonArray waiting;
    if (data.exists(QStringLiteral("sign-in-needed")))
        waiting << QStringLiteral("sign_in");
    if (held > 0)
        waiting << QStringLiteral("deletions");
    // The index's part (#641) becomes another key beside "sync" and "uploads".
    const QJsonObject status{
        {QStringLiteral("window"), server.value(QStringLiteral("app")).toBool() || chitra::SingleInstance::isRunning()},
        {QStringLiteral("working"), sync.value(QStringLiteral("running")).toBool() || uploading},
        {QStringLiteral("after_close"), chitra::config::resolve(chitra::config::readText(paths.configPath))
                                            .value(QStringLiteral("icloud.work_after_close")).toBool()},
        {QStringLiteral("sync"), sync},
        {QStringLiteral("uploads"), QJsonObject{{QStringLiteral("running"), uploading}, {QStringLiteral("left"), left},
                                                {QStringLiteral("failed"), failed}}},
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
    switch (syncserver::stop(chitra::Backend::defaultOptions().dataDir)) {
    case syncserver::Stop::NotRunning:
        out(QStringLiteral("Nothing is going on."));
        return 0;
    case syncserver::Stop::Stopped:
        out(QStringLiteral("Stopped. The next start of Chitra goes on from there."));
        return 0;
    case syncserver::Stop::AppOpen:
        return runtimeError(QStringLiteral("Chitra is open, so nothing was stopped. Shift+R in its window pauses library updates."));
    case syncserver::Stop::Failed:
        break;
    }
    return runtimeError(QStringLiteral("could not stop chitra-sync: it is still running"));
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
                                      "Shows whether a sync or uploads go on, also after the window has closed, and what waits\n"
                                      "for you. Starts nothing.")
                     : QStringLiteral("Usage: chitra stop\n\n"
                                      "Ends what goes on after the Chitra window has closed. The next start of Chitra goes on\n"
                                      "from there. Changes nothing while the window is open."));
        return 0;
    }
    if (!parser.positionalArguments().isEmpty())
        return usageError(command, QStringLiteral("unexpected argument \"%1\"").arg(parser.positionalArguments().first()));
    return isStatus ? status(parser.isSet(QStringLiteral("json"))) : stop();
}

} // namespace cli
