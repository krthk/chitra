// `chitra propose album` (#436): asks the running app to show the user an album to create, and
// waits for the answer. Only the app writes to iCloud, and only after the user presses Create.

#include "clicatalog.h"

#include <QCommandLineParser>
#include <QDBusConnection>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>

#include <chrono>

#include "albumproposal.h"
#include "backend.h"
#include "catalogquery.h"
#include "singleinstance.h"

namespace cli {

namespace {

using chitra::AlbumProposal;
using chitra::SingleInstance;

constexpr int kStartTimeoutMs = 30000;

// Starts the app and waits until it can be asked.
bool startAndWait() {
    QDBusServiceWatcher watcher(SingleInstance::serviceName(), QDBusConnection::sessionBus(),
                                QDBusServiceWatcher::WatchForRegistration);
    QEventLoop loop;
    QObject::connect(&watcher, &QDBusServiceWatcher::serviceRegistered, &loop, &QEventLoop::quit);
    QTimer::singleShot(kStartTimeoutMs, &loop, &QEventLoop::quit);
    if (!startApp({}))
        return false;
    if (!SingleInstance::isRunning())
        loop.exec();
    return SingleInstance::isRunning();
}

// `timeoutSec` 0 waits for as long as the user takes.
QJsonObject propose(const QString &title, const QStringList &ids, int timeoutSec) {
    const auto unanswered = [&](const QString &outcome, const QString &reason, const QString &message) {
        QJsonObject result{{QStringLiteral("outcome"), outcome}, {QStringLiteral("title"), title},
                           {QStringLiteral("requested"), ids.size()}, {QStringLiteral("added"), 0},
                           {QStringLiteral("skipped"), QJsonArray()}, {QStringLiteral("message"), message}};
        if (!reason.isEmpty())
            result.insert(QStringLiteral("reason"), reason);
        return result;
    };
    const QString unavailable = QStringLiteral("unavailable"), noApp = QStringLiteral("no_app");
    if (!QDBusConnection::sessionBus().isConnected())
        return unanswered(unavailable, noApp, QStringLiteral("there is no session bus to reach Chitra on"));
    if (!SingleInstance::isRunning()) {
        const chitra::Backend::Options paths = chitra::Backend::defaultOptions();
        QString error;
        if (!chitra::query::Catalog(paths.dataDir, paths.cacheDir).open(&error))
            return unanswered(unavailable, QStringLiteral("no_library"), error);
        if (!startAndWait())
            return unanswered(unavailable, noApp, QStringLiteral("could not start Chitra"));
    }
    note(QStringLiteral("waiting for your answer in the Chitra window"));
    QDBusPendingReply<QString> reply =
        SingleInstance::requestAlbum(title, ids, qEnvironmentVariable("XDG_ACTIVATION_TOKEN"));
    if (timeoutSec > 0) {
        QDBusPendingCallWatcher answered(reply);
        QEventLoop loop;
        QObject::connect(&answered, &QDBusPendingCallWatcher::finished, &loop, &QEventLoop::quit);
        QTimer::singleShot(std::chrono::seconds(timeoutSec), &loop, &QEventLoop::quit);
        if (!answered.isFinished())
            loop.exec();
        if (!reply.isFinished())
            return unanswered(QStringLiteral("unanswered"), {},
                              QStringLiteral("no answer within %1 seconds. The question stays open in the Chitra window, "
                                             "where the user can still create or cancel the album; proposing it again is "
                                             "refused until then. `chitra albums` lists it once it exists")
                                  .arg(timeoutSec));
    } else {
        reply.waitForFinished();
    }
    if (reply.isError()) {
        if (reply.error().type() == QDBusError::UnknownMethod)
            return unanswered(unavailable, noApp, QStringLiteral("the running Chitra is an older version: restart it"));
        // It answers when it quits, so it crashed or was killed.
        return unanswered(QStringLiteral("failed"), QStringLiteral("interrupted"),
                          QStringLiteral("Chitra ended without an answer; if you had pressed Create, check whether the "
                                         "album exists"));
    }
    return QJsonDocument::fromJson(reply.value().toUtf8()).object();
}

} // namespace

int runPropose(const QStringList &args) {
    const QString command = QStringLiteral("propose");
    QCommandLineParser parser;
    parser.addOption(QCommandLineOption(QStringLiteral("json")));
    parser.addOption(QCommandLineOption(QStringLiteral("timeout"), QString(), QStringLiteral("value")));
    parser.addOption(QCommandLineOption(QStringLiteral("help")));
    QStringList rest = args;
    rest.removeAt(1);
    if (!parser.parse(rest))
        return usageError(command, parser.errorText());
    if (parser.isSet(QStringLiteral("help"))) {
        out(QStringLiteral(
                "Usage: chitra propose album \"<title>\" <id>... [--timeout <seconds>] [--json]\n"
                "\n"
                "Shows the album and its photos in the Chitra window, starting Chitra if needed, and waits\n"
                "for you to press Create or Cancel. Nothing is written to iCloud before Create.\n"
                "`-` reads ids from standard input, one per line; at most %1 photos.\n"
                "\n"
                "With --timeout it stops waiting after that long. The question stays in the window, and you\n"
                "can still answer it.\n"
                "\n"
                "Only photos of the Personal Library can be added; others are skipped.\n"
                "Exit code: 0 created, 3 cancelled, 4 no answer in time, 1 failed or unavailable,\n"
                "2 a mistake in the arguments.")
                .arg(AlbumProposal::kMaxPhotos));
        return 0;
    }
    const QStringList given = parser.positionalArguments();
    if (given.value(0) != QLatin1String("album"))
        return usageError(command, QStringLiteral("only an album can be proposed: chitra propose album \"<title>\" <id>..."));
    const QString title = given.value(1).trimmed();
    if (const QString problem = AlbumProposal::titleProblem(title); !problem.isEmpty())
        return usageError(command, problem);
    QStringList ids;
    if (!photoIds(given.mid(2), &ids))
        return runtimeError(QStringLiteral("could not read standard input"));
    if (ids.isEmpty())
        return usageError(command, QStringLiteral("give at least one photo id, or - to read them from standard input"));
    if (ids.size() > AlbumProposal::kMaxPhotos)
        return usageError(command, QStringLiteral("%1 photos are too many: at most %2 fit in one proposal")
                                       .arg(ids.size()).arg(AlbumProposal::kMaxPhotos));

    int timeoutSec = 0;
    if (parser.isSet(QStringLiteral("timeout"))) {
        bool ok = false;
        timeoutSec = parser.value(QStringLiteral("timeout")).toInt(&ok);
        if (!ok || timeoutSec < 1 || timeoutSec > 86400)
            return usageError(command, QStringLiteral("--timeout must be from 1 to 86400 seconds"));
    }

    const QJsonObject result = propose(title, ids, timeoutSec);
    const QString outcome = result.value(QStringLiteral("outcome")).toString();
    if (parser.isSet(QStringLiteral("json"))) {
        out(QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact)));
    } else {
        if (outcome == QLatin1String("created"))
            out(clean(QStringLiteral("created %1  %2  (%3 of %4 photos)")
                          .arg(result.value(QStringLiteral("album_id")).toString(), title)
                          .arg(result.value(QStringLiteral("added")).toInt())
                          .arg(result.value(QStringLiteral("requested")).toInt())));
        else
            note(outcome);
        if (const QString message = result.value(QStringLiteral("message")).toString(); !message.isEmpty())
            note(message);
        for (const QJsonValue &value : result.value(QStringLiteral("skipped")).toArray()) {
            const QJsonObject item = value.toObject();
            note(QStringLiteral("skipped %1: %2")
                     .arg(item.value(QStringLiteral("id")).toString(), item.value(QStringLiteral("reason")).toString()));
        }
    }
    return outcome == QLatin1String("created")      ? 0
           : outcome == QLatin1String("cancelled")  ? 3
           : outcome == QLatin1String("unanswered") ? 4
                                                    : 1;
}

} // namespace cli
