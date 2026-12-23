// Single instance (F0.5), proven with real processes: this test is the running
// instance and launches itself again as the "second launch". Needs a session bus,
// which CMake gives it with dbus-run-session.

#include <QColor>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "backend.h"
#include "fixture_assets.h"
#include "singleinstance.h"

#include <pwd.h>
#include <unistd.h>

using chitra::SingleInstance;

namespace {

// Child modes: `--claim` exits 0 when it became the instance, 2 when the name was taken;
// `--forward TOKEN URI...` exits 0 when the running instance accepted the hand-over, 1 otherwise.
int runChild(const QStringList &args) {
    if (args.value(1) == QLatin1String("--claim")) {
        SingleInstance instance;
        return instance.claim() ? 0 : 2;
    }
    return SingleInstance::forward(args.mid(3), args.value(2)) ? 0 : 1;
}

} // namespace

class SingleInstanceTests : public QObject {
    Q_OBJECT
    QTemporaryDir m_dataHome;

    // Starts a copy of this test binary without blocking this process's event loop,
    // which has to answer the child's D-Bus call.
    std::unique_ptr<QProcess> launch(const QStringList &args) {
        auto process = std::make_unique<QProcess>();
        process->setProcessChannelMode(QProcess::ForwardedChannels);
        process->start(QCoreApplication::applicationFilePath(), args);
        return process;
    }

    // A library of three photos where the CLI looks for it, and a sidecar that downloads "ok",
    // fails "bad" and never answers for "slow".
    bool makeLibrary() {
        qputenv("XDG_CACHE_HOME", m_dataHome.filePath("cache").toUtf8());
        qputenv("XDG_CONFIG_HOME", m_dataHome.filePath("config").toUtf8());
        const QString dataDir = m_dataHome.filePath("chitra"), cacheDir = m_dataHome.filePath("cache/chitra");
        if (!QDir().mkpath(dataDir) || !QDir().mkpath(cacheDir + "/display"))
            return false;
        chitra::CatalogDb db(dataDir + "/catalog.db");
        if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
            return false;
        QVector<chitra::LightAsset> assets;
        for (const char *id : {"ok", "bad", "slow", "a/b+c=%|d"}) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QLatin1String(id);
            a.filename = QStringLiteral("IMG.HEIC");
            a.originalChecksum = QStringLiteral("cs-") + QLatin1String(id);
            a.captureEpochMs = 1783641600000LL + assets.size() * 1000;
            a.localDay = 20260710;
            a.width = 400;
            a.height = 300;
            assets.push_back(a);
        }
        QImage image(400, 300, QImage::Format_RGB32);
        image.fill(QColor(20, 200, 40));
        if (!image.save(cacheDir + "/display/shown.png") || !fixtures::seedAssets(db, "icloud", assets)
            || !db.recordCacheEntry("icloud|a/b+c=%|d", chitra::CacheTier::Display, "display/shown.png", 1, 1))
            return false;
        QFile sidecar(sidecarPath());
        return sidecar.open(QIODevice::WriteOnly)
            && sidecar.write("#!/usr/bin/env python3\n"
                             "import json, os, sys\n"
                             "cache = os.path.join(os.environ['XDG_CACHE_HOME'], 'chitra')\n"
                             "def emit(**obj):\n"
                             "    print(json.dumps(obj), flush=True)\n"
                             "for line in sys.stdin:\n"
                             "    msg = json.loads(line)\n"
                             "    cmd = msg.get('cmd')\n"
                             "    if cmd == 'hello':\n"
                             "        emit(event='hello', id=msg.get('id'), ok=True)\n"
                             "    elif cmd == 'auth_resume':\n"
                             "        emit(event='auth_state', state='authenticated', apple_id='test@example.com', hint='')\n"
                             "    elif cmd == 'fetch_assets' and msg['tier'] == 'original':\n"
                             "        for aid in msg['asset_ids']:\n"
                             "            asset = dict(source_id='icloud', asset_id=aid, tier='original')\n"
                             "            if aid == 'ok':\n"
                             "                os.makedirs(os.path.join(cache, 'originals'), exist_ok=True)\n"
                             "                with open(os.path.join(cache, 'originals', 'ok.heic'), 'wb') as f:\n"
                             "                    f.write(b'downloaded original')\n"
                             "                emit(event='asset_ready', cache_key='cs-ok', rel_path='originals/ok.heic', **asset)\n"
                             "            elif aid == 'bad':\n"
                             "                emit(event='asset_failed', reason='record gone', **asset)\n"
                             "    elif cmd == 'shutdown':\n"
                             "        break\n") > 0
            && sidecar.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }
    QString sidecarPath() const { return m_dataHome.filePath("fake-sync"); }

    static std::unique_ptr<QProcess> chitraCli(const QStringList &args) {
        auto process = std::make_unique<QProcess>();
        // `show` can start the app: never on the desktop, even when this test is run by hand.
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("QT_QPA_PLATFORM", "offscreen");
        env.remove("DISPLAY");
        env.remove("WAYLAND_DISPLAY");
        process->setProcessEnvironment(env);
        process->start(QCoreApplication::applicationDirPath() + "/chitra", args);
        return process;
    }

    static bool ended(const QProcess &process) { return process.state() == QProcess::NotRunning; }

    static int finish(QProcess &process) {
        if (!process.waitForFinished(15000)) {
            process.kill();
            return -1;
        }
        return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
    }

private slots:
    void initTestCase() {
        if (!QDBusConnection::sessionBus().isConnected())
            QSKIP("no session bus (run under dbus-run-session)");
        if (!qEnvironmentVariableIsSet("CHITRA_TEST_PRIVATE_BUS"))
            QSKIP("not on a private session bus (run it with ctest)");
        QVERIFY(m_dataHome.isValid());
        // Children inherit this: all of them name the same catalog, apart from any real one.
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
    }

    void nameIsScopedToTheDataDirectory() {
        const QString here = SingleInstance::serviceName();
        qputenv("XDG_DATA_HOME", (m_dataHome.path() + QStringLiteral("/other")).toUtf8());
        const QString other = SingleInstance::serviceName();
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QVERIFY(here.startsWith(QLatin1String("org.chitra.Chitra.")));
        QVERIFY(here != other);
        QCOMPARE(SingleInstance::serviceName(), here);
    }

    void onlyTheAccountsOwnCatalogGetsThePlainName() {
        // serviceName() only reads paths: nothing here touches the real catalog.
        const QByteArray savedHome = qgetenv("HOME");
        const QByteArray savedData = qgetenv("XDG_DATA_HOME");
        const QByteArray accountHome = getpwuid(getuid())->pw_dir;

        // The installed app: the login's home, XDG_DATA_HOME unset or pointing at the default.
        qputenv("HOME", accountHome);
        qunsetenv("XDG_DATA_HOME");
        const QString installed = SingleInstance::serviceName();
        qputenv("XDG_DATA_HOME", accountHome + "/.local/share/");
        const QString installedExplicit = SingleInstance::serviceName();
        // A QA run: a private HOME, so the same relative path names another catalog.
        qputenv("HOME", m_dataHome.path().toUtf8());
        qunsetenv("XDG_DATA_HOME");
        const QString privateHome = SingleInstance::serviceName();

        qputenv("HOME", savedHome);
        qputenv("XDG_DATA_HOME", savedData);
        QCOMPARE(installed, QStringLiteral("org.chitra.Chitra"));
        QCOMPARE(installedExplicit, QStringLiteral("org.chitra.Chitra"));
        QVERIFY(privateHome.startsWith(QLatin1String("org.chitra.Chitra.i")));
        QVERIFY(SingleInstance::serviceName().startsWith(QLatin1String("org.chitra.Chitra.i")));
    }

    void launchWithNobodyRunningHasNothingToForwardTo() {
        auto second = launch({QStringLiteral("--forward"), QString(), QStringLiteral("file:///x")});
        QCOMPARE(finish(*second), 1);
    }

    void secondProcessCannotClaimTheName() {
        SingleInstance running;
        QVERIFY(running.claim());
        auto second = launch({QStringLiteral("--claim")});
        QCOMPARE(finish(*second), 2);
    }

    void relaunchWithFilesReachesTheRunningInstance() {
        SingleInstance running;
        QVERIFY(running.claim());
        QSignalSpy opened(&running, &SingleInstance::openRequested);
        QSignalSpy activated(&running, &SingleInstance::activateRequested);

        const QStringList uris = {QStringLiteral("file:///tmp/a%20b.jpg"), QStringLiteral("file:///tmp/c.mov")};
        auto second = launch(QStringList{QStringLiteral("--forward"), QStringLiteral("tok-123")} + uris);
        QVERIFY(opened.wait(15000));
        QCOMPARE(finish(*second), 0);

        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.at(0).at(0).toStringList(), uris);
        QCOMPARE(opened.at(0).at(1).toString(), QStringLiteral("tok-123"));
        // The window is brought forward with the same token.
        QCOMPARE(activated.size(), 1);
        QCOMPARE(activated.at(0).at(0).toString(), QStringLiteral("tok-123"));
    }

    void relaunchWithoutFilesJustActivates() {
        SingleInstance running;
        QVERIFY(running.claim());
        QSignalSpy opened(&running, &SingleInstance::openRequested);
        QSignalSpy activated(&running, &SingleInstance::activateRequested);

        auto second = launch({QStringLiteral("--forward"), QStringLiteral("tok-9")});
        QVERIFY(activated.wait(15000));
        QCOMPARE(finish(*second), 0);

        QCOMPARE(activated.at(0).at(0).toString(), QStringLiteral("tok-9"));
        QCOMPARE(opened.size(), 0);
    }

    void aSuccessorCanClaimOnceTheInstanceIsGone() {
        {
            SingleInstance first;
            QVERIFY(first.claim());
        }
        auto next = launch({QStringLiteral("--claim")});
        QCOMPARE(finish(*next), 0);
    }

    void showUrisCarryAnyId() {
        for (const QString &key : {QStringLiteral("icloud|A1"), QStringLiteral("icloud_shared|a/b+c=%|d ../é")}) {
            const QString uri = chitra::showUri(key);
            // As an argument of a first launch, too.
            QCOMPARE(chitra::urisFromArguments({uri}, QDir::currentPath()).size(), 1);
            QCOMPARE(chitra::showUriKey(chitra::urisFromArguments({uri}, QDir::currentPath()).constFirst()), key);
        }
        QCOMPARE(chitra::showUriKey(QStringLiteral("file:///tmp/a.jpg")), QString());
    }

    // The built `chitra` against a running app: this process, with a scripted sidecar.
    void exportAndShowReachTheRunningApp() {
        QVERIFY(makeLibrary());
        const QString to = m_dataHome.filePath("out");
        SingleInstance running;
        QVERIFY(running.claim());
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        QVERIFY(options.dataDir.startsWith(m_dataHome.path()) && options.cacheDir.startsWith(m_dataHome.path()));
        options.sessionDir = m_dataHome.filePath("session");
        options.syncExecutable = sidecarPath();
        options.autoStartICloud = true;
        chitra::Backend backend(options);
        backend.serve(&running);

        const auto missing = [](const QJsonObject &result) {
            QStringList lines;
            for (const QJsonValue &value : result.value("missing").toArray())
                lines << value.toObject().value("id").toString() + ": " + value.toObject().value("reason").toString();
            return lines;
        };
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);

        // One arrives, one fails, one never ends.
        QSignalSpy requested(&running, &SingleInstance::downloadRequested);
        QSignalSpy gone(&running, &SingleInstance::callerGone);
        auto process = chitraCli({"export", "slow", "bad", "ok", "--to", to, "--size", "original", "--timeout", "2",
                                  "--force", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->exitCode(), 3);
        const QJsonObject result = QJsonDocument::fromJson(process->readAllStandardOutput()).object();
        const QByteArray progress = process->readAllStandardError();
        QCOMPARE(result.value("exported").toArray().size(), 1);
        const QJsonObject exported = result.value("exported").toArray().at(0).toObject();
        QCOMPARE(exported.value("id").toString(), QStringLiteral("ok"));
        QCOMPARE(exported.value("size").toString(), QStringLiteral("original"));
        QCOMPARE(fixtures::readFile(exported.value("file").toString()), QByteArray("downloaded original"));
        QCOMPARE(missing(result), (QStringList{"bad: record gone", "slow: timed out waiting for the download"}));
        QVERIFY2(progress.contains("2 of 3"), progress.constData());
        // The app hears that the caller of "slow" gave up.
        QTRY_COMPARE_WITH_TIMEOUT(gone.size(), 1, 15000);
        QCOMPARE(gone.at(0).at(0).toString(), requested.at(0).at(3).toString());
        QVERIFY(!gone.at(0).at(0).toString().isEmpty());

        // Signed out while a download is awaited: it ends, with the reason.
        process = chitraCli({"export", "slow", "--to", to, "--size", "original", "--json"});
        QSignalSpy asked(&running, &SingleInstance::downloadRequested);
        QTRY_COMPARE_WITH_TIMEOUT(asked.size(), 1, 15000);
        backend.signOut();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 3);
        QVERIFY(process->readAllStandardOutput().contains("signed out"));

        // And while signed out, nothing can arrive: said at once, not after the timeout.
        process = chitraCli({"export", "slow", "--to", to, "--size", "original", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(missing(QJsonDocument::fromJson(process->readAllStandardOutput()).object()),
                 QStringList{"slow: Chitra is offline or signed out of iCloud"});

        // Show: that photo, by id, and the window comes forward.
        QSignalSpy activated(&running, &SingleInstance::activateRequested);
        process = chitraCli({"show", "a/b+c=%|d"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 0);
        QTRY_VERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QStringLiteral("a/b+c=%|d"));
        QCOMPARE(activated.size(), 1);

        // The same two through `chitra mcp`, started as Codex does: no session bus address.
        backend.closeViewer();
        QVERIFY(QDir().mkpath(m_dataHome.filePath("run")));
        const QString socket = QString::fromUtf8(qgetenv("DBUS_SESSION_BUS_ADDRESS")).section("path=", 1).section(',', 0, 0);
        // A second name for the socket: libdbus does not follow a symbolic link to it.
        QCOMPARE(::link(socket.toLocal8Bit().constData(), m_dataHome.filePath("run/bus").toLocal8Bit().constData()), 0);
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove("DBUS_SESSION_BUS_ADDRESS");
        // Should it miss the running app and start one, that must not open a window.
        for (const char *name : {"DISPLAY", "WAYLAND_DISPLAY"})
            env.remove(QLatin1String(name));
        env.insert("QT_QPA_PLATFORM", "offscreen");
        env.insert("OMARCHY_LOOK_SCREENSHOT", m_dataHome.filePath("mcp-shot.png")); // and it must quit
        env.insert("XDG_RUNTIME_DIR", m_dataHome.filePath("run"));
        QProcess server;
        server.setProcessEnvironment(env);
        server.start(QCoreApplication::applicationDirPath() + "/chitra", {"mcp"});
        server.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-11-25\"}}\n"
                     "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"show\","
                     "\"arguments\":{\"id\":\"a/b+c=%|d\"}}}\n");
        server.closeWriteChannel();
        QTRY_VERIFY_WITH_TIMEOUT(ended(server), 15000);
        const QByteArray replies = server.readAllStandardOutput();
        QVERIFY2(replies.contains("\"shown\":\"a/b+c=%|d\""), replies.constData());
        QTRY_VERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QStringLiteral("a/b+c=%|d"));
    }

    // With no app running, `show` starts one, which opens the photo.
    void showStartsTheApp() {
        QVERIFY(QFile::exists(sidecarPath()) || makeLibrary());
        const QString shot = m_dataHome.filePath("shot.png");
        // The started app saves a picture of its window and quits (see main.cpp).
        qputenv("OMARCHY_LOOK_SCREENSHOT", shot.toUtf8());
        qputenv("CHITRA_SYNC_BIN", sidecarPath().toUtf8());
        auto process = chitraCli({"show", "a/b+c=%|d"});
        const bool finished = process->waitForFinished(15000);
        qunsetenv("OMARCHY_LOOK_SCREENSHOT");
        qunsetenv("CHITRA_SYNC_BIN");
        QVERIFY(finished);
        QCOMPARE(process->exitCode(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(!QImage(shot).isNull(), 30000);
        const QImage window(shot);
        const QColor middle = window.pixelColor(window.width() / 2, window.height() / 2);
        QVERIFY2(std::abs(middle.red() - 20) < 12 && std::abs(middle.green() - 200) < 12 && std::abs(middle.blue() - 40) < 12,
                 qPrintable(middle.name()));
        QTRY_VERIFY_WITH_TIMEOUT(!SingleInstance::isRunning(), 15000);
    }

    void argumentsBecomeAbsoluteUris() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile photo(dir.filePath(QStringLiteral("a b.jpg")));
        QVERIFY(photo.open(QIODevice::WriteOnly));
        photo.close();

        const QStringList uris = chitra::urisFromArguments(
            {QStringLiteral("-x"), QStringLiteral("a b.jpg"), QStringLiteral("missing.jpg"),
             QStringLiteral("https://example.com/p.jpg")},
            dir.path());
        QCOMPARE(uris, (QStringList{QUrl::fromLocalFile(photo.fileName()).toString(QUrl::FullyEncoded),
                                    QStringLiteral("https://example.com/p.jpg")}));
    }
};

int main(int argc, char *argv[]) {
    const QByteArray mode = argc > 1 ? argv[1] : "";
    if (mode == "--claim" || mode == "--forward") {
        QCoreApplication app(argc, argv);
        return runChild(app.arguments());
    }
    QGuiApplication app(argc, argv); // for Backend
    SingleInstanceTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "single_instance_tests.moc"
