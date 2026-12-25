// Single instance (F0.5), proven with real processes: this test is the running
// instance and launches itself again as the "second launch". Needs a session bus,
// which CMake gives it with dbus-run-session.

#include <QColor>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingReply>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QSocketNotifier>
#include <QTemporaryDir>
#include <QtTest>

#include "backend.h"
#include "clicatalog.h"
#include "fixture_assets.h"
#include "schemamigrations.h"
#include "singleinstance.h"

#include <pwd.h>
#include <unistd.h>
#include "albumproposal.h"

using chitra::SingleInstance;

namespace {

// Child modes: `--claim` exits 0 when it became the instance, 2 when the name was taken;
// `--forward TOKEN URI...` exits 0 when the running instance accepted the hand-over, 1 otherwise;
// `--stall` becomes the instance, says so, and never answers a download until its stdin closes.
int runChild(const QStringList &args) {
    if (args.value(1) == QLatin1String("--claim")) {
        SingleInstance instance;
        return instance.claim() ? 0 : 2;
    }
    if (args.value(1) == QLatin1String("--stall")) {
        SingleInstance instance;
        if (!instance.claim())
            return 2;
        QSocketNotifier closed(STDIN_FILENO, QSocketNotifier::Read);
        // Not qApp: that is a QGuiApplication here, and a child is only a QCoreApplication.
        QObject::connect(&closed, &QSocketNotifier::activated, &closed, &QCoreApplication::quit);
        QTextStream(stdout) << "claimed" << Qt::endl;
        return QCoreApplication::exec();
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
                             "import json, os, sys, time\n"
                             "cache = os.path.join(os.environ['XDG_CACHE_HOME'], 'chitra')\n"
                             "def emit(**obj):\n"
                             "    print(json.dumps(obj), flush=True)\n"
                             "for line in sys.stdin:\n"
                             "    msg = json.loads(line)\n"
                             "    cmd = msg.get('cmd')\n"
                             "    if cmd == 'hello':\n"
                             "        emit(event='hello', id=msg.get('id'), ok=True, asset_links=True)\n"
                             "    elif cmd == 'auth_resume':\n"
                             "        emit(event='auth_state', state='authenticated', apple_id='test@example.com', hint='')\n"
                             "        emit(event='capabilities', canAlbums=True)\n"
                             "    elif cmd == 'asset_link':\n"
                             "        aid = msg['asset_id']\n"
                             "        with open(os.path.join(os.environ['XDG_DATA_HOME'], 'link-commands'), 'a') as f:\n"
                             "            f.write(aid + '\\n')\n"
                             "        link = {'huge': dict(size=6000000000, expires=1798062180), 'clip': dict(size=19),\n"
                             "                'raw': dict(size=52428801), 'big': dict(size=7000000000),\n"
                             "                'mid': dict(size=2097152),\n"
                             "                'late': dict(size=7000000000)}.get(aid)\n"
                             "        while aid == 'late' and not os.path.exists(\n"
                             "                os.path.join(os.environ['XDG_DATA_HOME'], 'link-release')):\n"
                             "            time.sleep(0.02)\n"
                             "        answer = dict(event='asset_link', source_id='icloud', asset_id=aid, request_id=msg['request_id'])\n"
                             "        if link:\n"
                             "            emit(url='https://links.example/' + aid, **link, **answer)\n"
                             "        elif aid != 'stuck':\n"
                             "            emit(error='record gone', **answer)\n"
                             "    elif cmd in ('album_create', 'album_add'):\n"
                             "        with open(os.path.join(os.environ['XDG_DATA_HOME'], 'album-commands'), 'a') as f:\n"
                             "            f.write(' '.join([cmd, msg.get('title') or ' '.join(msg['asset_ids'])]) + '\\n')\n"
                             "        while msg.get('title') == 'Slow' and not os.path.exists(\n"
                             "                os.path.join(os.environ['XDG_DATA_HOME'], 'album-release')):\n"
                             "            time.sleep(0.02)\n"
                             "        if cmd == 'album_create':\n"
                             "            emit(event='album_created', id=msg['id'], ok=True, album_id='ALBUM')\n"
                             "        else:\n"
                             "            emit(event='album_added', id=msg['id'], ok=True, added=msg['asset_ids'], failed=[])\n"
                             "    elif cmd == 'fetch_assets' and msg['tier'] == 'original':\n"
                             "        for aid in msg['asset_ids']:\n"
                             "            asset = dict(source_id='icloud', asset_id=aid, tier='original')\n"
                             "            name = {'ok': 'ok.heic', 'clip': 'clip.mov', 'raw': 'raw.dng'}.get(aid)\n"
                             "            if name:\n"
                             "                os.makedirs(os.path.join(cache, 'originals'), exist_ok=True)\n"
                             "                with open(os.path.join(cache, 'originals', name), 'wb') as f:\n"
                             "                    f.write(b'downloaded original')\n"
                             "                    if aid == 'raw':\n"
                             "                        f.truncate(50 * 1024 * 1024 + 1)\n"
                             "                emit(event='asset_ready', cache_key='cs-' + aid, rel_path='originals/' + name, **asset)\n"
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

    // The same library with more photos, and tests/fetch_sidecar.py as chitra-sync, for commands
    // that download while no app runs (#500).
    bool makeFetchLibrary() {
        for (const char *file : {"journal", "hold", "auth"})
            QFile::remove(m_dataHome.filePath(file));
        QDir(m_dataHome.filePath("cache/chitra/originals")).removeRecursively();
        QDir(m_dataHome.filePath("out")).removeRecursively();
        QFile::remove(m_dataHome.filePath("config/chitra/config.toml"));
        if (!makeLibrary())
            return false;
        chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
        if (!db.open() || sqlite3_exec(db.handle(), "DELETE FROM cache_entries WHERE tier = 'original'", nullptr, nullptr, nullptr))
            return false;
        for (const char *id : {"held1", "held2", "next1", "next2", "huge"}) {
            const QByteArray sql = QStringLiteral(
                "INSERT OR IGNORE INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum) "
                "VALUES ('icloud', '%1', '%1.MOV', 'video', 4, 3, 'cs-%1');"
                "INSERT OR IGNORE INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
                "media_kinds) VALUES ('icloud', '%1', 'PrimarySync', '%1', 1783641600000, 20260710, %2);")
                .arg(QLatin1String(id)).arg(id == QByteArray("huge") ? int(chitra::MediaVideo) : 0).toUtf8();
            if (sqlite3_exec(db.handle(), sql.constData(), nullptr, nullptr, nullptr) != SQLITE_OK)
                return false;
        }
        QFile::remove(fetchSidecarPath());
        qputenv("CHITRA_TEST_SYNC_SRC", CHITRA_SOURCE_DIR "/sync/src");
        return QFile::copy(CHITRA_SOURCE_DIR "/tests/fetch_sidecar.py", fetchSidecarPath())
            && QFile::setPermissions(fetchSidecarPath(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }

    QString fetchSidecarPath() const { return m_dataHome.filePath("fetch-sync"); }

    static std::unique_ptr<QProcess> fetchingCli(const QStringList &args, const QString &sidecar) {
        qputenv("CHITRA_SYNC_BIN", sidecar.toUtf8());
        const QByteArray offline = qgetenv("CHITRA_OFFLINE"); // the test runners set it
        qputenv("CHITRA_OFFLINE", "0");
        auto process = chitraCli(args);
        if (offline.isNull())
            qunsetenv("CHITRA_OFFLINE");
        else
            qputenv("CHITRA_OFFLINE", offline);
        qunsetenv("CHITRA_SYNC_BIN");
        return process;
    }
    std::unique_ptr<QProcess> exportOriginals(const QStringList &ids, const QString &to = "out") {
        return fetchingCli(QStringList{"export"} + ids + QStringList{"--to", m_dataHome.filePath(to), "--size", "original", "--json"},
                           fetchSidecarPath());
    }

    // What the stand-in sidecars did, in order, without their process ids.
    QStringList journal(QSet<QString> *pids = nullptr) const {
        QStringList steps;
        const QStringList lines = QString::fromUtf8(fixtures::readFile(m_dataHome.filePath("journal"))).split('\n', Qt::SkipEmptyParts);
        for (const QString &line : lines) {
            if (pids)
                pids->insert(line.section(' ', 0, 0));
            steps << line.section(' ', 1);
        }
        return steps;
    }
    // Never two at once: each one that got its turn ended before the next one's began.
    bool oneAtATime(int turns) const {
        QStringList got, expected;
        const QStringList lines = QString::fromUtf8(fixtures::readFile(m_dataHome.filePath("journal"))).split('\n', Qt::SkipEmptyParts);
        for (const QString &line : lines) {
            if (line.endsWith(" start")) {
                got << line;
                expected << line << QString(line).replace(" start", " stop");
            } else if (line.endsWith(" stop")) {
                got << line;
            }
        }
        return got.size() == 2 * turns && got == expected;
    }
    bool sidecarsGone() const {
        QSet<QString> pids;
        journal(&pids);
        return std::none_of(pids.cbegin(), pids.cend(), [](const QString &pid) { return QFile::exists("/proc/" + pid + "/cmdline")
                                                                                     && !fixtures::readFile("/proc/" + pid + "/cmdline").isEmpty(); });
    }
    bool mark(const char *file, const QByteArray &text = {}) const {
        QFile f(m_dataHome.filePath(file));
        return f.open(QIODevice::WriteOnly) && f.write(text) == text.size();
    }
    static QStringList reasons(const QJsonObject &result) {
        QStringList lines;
        for (const QJsonValue &value : result.value("missing").toArray())
            lines << value.toObject().value("id").toString() + ": " + value.toObject().value("reason").toString();
        return lines;
    }
    static QStringList exportedIds(const QJsonObject &result) {
        QStringList ids;
        for (const QJsonValue &value : result.value("exported").toArray())
            ids << value.toObject().value("id").toString();
        ids.sort();
        return ids;
    }
    static QJsonObject output(QProcess &process) {
        return QJsonDocument::fromJson(process.readAllStandardOutput()).object();
    }

    // For the message of a failed check.
    static QString status(QProcess &process) {
        return QStringLiteral("state %1, exit code %2 (%3), stderr: %4")
            .arg(process.state()).arg(process.exitCode()).arg(process.errorString(),
                                                              QString::fromUtf8(process.readAllStandardError()));
    }

    static int finish(QProcess &process) {
        if (!process.waitForFinished(15000)) {
            qWarning().noquote() << "still running:" << status(process);
            process.kill();
            return -1;
        }
        if (process.exitStatus() == QProcess::NormalExit)
            return process.exitCode();
        qWarning().noquote() << "crashed:" << status(process);
        return -2;
    }

private slots:
    void initTestCase() {
        if (!QDBusConnection::sessionBus().isConnected())
            QSKIP("no session bus (run under dbus-run-session)");
        if (!qEnvironmentVariableIsSet("CHITRA_TEST_PRIVATE_BUS"))
            QSKIP("not on a private session bus (run it with ctest)");
        QVERIFY(m_dataHome.isValid());
        qunsetenv("CHITRA_MCP_MAX_READ_MB"); // whoever runs the suite may have one: servers here don't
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

        // `get` through `chitra mcp` has the app download the same way, and the file is read back.
        // (The export's download is removed from the cache first.)
        QVERIFY(QFile::remove(m_dataHome.filePath("cache/chitra/originals/ok.heic")));
        {
            auto mcp = chitraCli({"mcp"});
            // The app is this process: waiting has to run its event loop.
            const auto ask = [&](const QByteArray &request) {
                mcp->write(request + '\n');
                if (!QTest::qWaitFor([&] { return mcp->canReadLine(); }, 30000))
                    return QJsonObject();
                return QJsonDocument::fromJson(mcp->readLine()).object().value("result").toObject();
            };
            QVERIFY(!ask("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                         "\"params\":{\"protocolVersion\":\"2025-11-25\"}}").isEmpty());
            // One more photo, already in the cache: the files come in the order asked for.
            chitra::CatalogDb db(options.dataDir + "/catalog.db");
            QVERIFY(db.open());
            QFile shown(m_dataHome.filePath("cache/chitra/originals/shown.heic"));
            QVERIFY(shown.open(QIODevice::WriteOnly) && shown.write("cached original") == 15);
            shown.close();
            QVERIFY(db.recordCacheEntry("cs-a/b+c=%|d", chitra::CacheTier::Original, "originals/shown.heic", 15, 1));
            QSignalSpy wanted(&running, &SingleInstance::downloadRequested);
            const QJsonObject got =
                ask("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"get\","
                    "\"arguments\":{\"ids\":[\"ok\",\"a/b+c=%|d\",\"bad\"],\"size\":\"original\"}}}")
                    .value("structuredContent").toObject();
            QCOMPARE(wanted.size(), 2);
            QCOMPARE(missing(got), QStringList{"bad: record gone"});
            const QJsonArray files = got.value("files").toArray();
            QCOMPARE(files.size(), 2);
            QCOMPARE(files.at(0).toObject().value("id").toString(), QStringLiteral("ok"));
            QCOMPARE(files.at(1).toObject().value("id").toString(), QStringLiteral("a/b+c=%|d"));
            const QString uri = files.at(0).toObject().value("uri").toString();
            const QByteArray read = QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", 3}, {"method", "resources/read"},
                                                              {"params", QJsonObject{{"uri", uri}}}})
                                        .toJson(QJsonDocument::Compact);
            const QJsonObject contents = ask(read).value("contents").toArray().at(0).toObject();
            QCOMPARE(QByteArray::fromBase64(contents.value("blob").toString().toLatin1()),
                     QByteArray("downloaded original"));

            // Hidden while `get` waits for another photo's download: nothing of it is listed.
            const auto hide = connect(&running, &SingleInstance::downloadRequested, this, [&db] {
                sqlite3_exec(db.handle(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'ok'", nullptr, nullptr, nullptr);
            });
            const QJsonObject later =
                ask("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"get\","
                    "\"arguments\":{\"ids\":[\"ok\",\"bad\"],\"size\":\"original\"}}}");
            disconnect(hide);
            QCOMPARE(wanted.size(), 3); // "ok" was in the cache: only "bad" was asked for
            const QJsonObject listed = later.value("structuredContent").toObject();
            QCOMPARE(listed.value("files").toArray(), QJsonArray());
            QCOMPARE(listed.value("not_found").toArray(), QJsonArray{"ok"});
            QCOMPARE(missing(listed), QStringList{"bad: record gone"});
            QCOMPARE(later.value("content").toArray().size(), 1); // the list alone: no link, no picture
            QCOMPARE(sqlite3_exec(db.handle(), "UPDATE assets SET is_hidden = 0 WHERE asset_id = 'ok'", nullptr, nullptr, nullptr), SQLITE_OK);
            mcp->closeWriteChannel();
            QTRY_VERIFY_WITH_TIMEOUT(ended(*mcp), 15000);
        }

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

    // Files too large for one MCP message (#490): `get` gives iCloud's own link to them.
    void largeOriginalsComeAsLinks() {
        QVERIFY(makeLibrary());
        QFile::remove(m_dataHome.filePath("link-release"));
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        QVERIFY(options.dataDir.startsWith(m_dataHome.path()) && options.cacheDir.startsWith(m_dataHome.path()));
        {
            // Videos, except "raw".
            chitra::CatalogDb db(options.dataDir + "/catalog.db");
            QVERIFY(db.open());
            const auto add = [&](const char *id, const char *name, int kinds, int hidden = 0, int deleted = 0) {
                const QByteArray sql = QStringLiteral(
                    "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum) "
                    "VALUES ('icloud', '%1', '%2', 'video', 4, 3, 'cs-%1');"
                    "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
                    "media_kinds, is_hidden, is_deleted) VALUES ('icloud', '%1', 'PrimarySync', '%1', 1783641600000, "
                    "20260710, %3, %4, %5);").arg(id, name).arg(kinds).arg(hidden).arg(deleted).toUtf8();
                return sqlite3_exec(db.handle(), sql.constData(), nullptr, nullptr, nullptr) == SQLITE_OK;
            };
            QVERIFY(add("huge", "IMG_2.MOV", chitra::MediaVideo) && add("clip", "IMG_3.MOV", chitra::MediaVideo)
                    && add("stuck", "IMG_4.MOV", chitra::MediaVideo) && add("raw", "IMG_5.DNG", 0)
                    && add("hid", "IMG_6.MOV", chitra::MediaVideo, 1) && add("del", "IMG_7.MOV", chitra::MediaVideo, 0, 1)
                    && add("big", "IMG_8.MOV", chitra::MediaVideo) && add("late", "IMG_9.MOV", chitra::MediaVideo)
                    && add("mid", "IMG_10.MOV", chitra::MediaVideo));
        }
        SingleInstance running;
        QVERIFY(running.claim());
        options.sessionDir = m_dataHome.filePath("session");
        options.syncExecutable = sidecarPath();
        options.autoStartICloud = true;
        chitra::Backend backend(options);
        backend.serve(&running);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);
        // The photos the sidecar was asked for a link to.
        const auto asked = [&] {
            return QString::fromUtf8(fixtures::readFile(m_dataHome.filePath("link-commands"))).split('\n', Qt::SkipEmptyParts);
        };

        // Another program on the bus: a call from this connection to itself can't have a delayed reply.
        QDBusConnection caller = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "link-caller");
        const auto disconnect = qScopeGuard([] { QDBusConnection::disconnectFromBus("link-caller"); });
        const auto link = [&](const QString &source, const QString &id) {
            const QString service = SingleInstance::serviceName();
            QDBusMessage message = QDBusMessage::createMethodCall(service, '/' + QString(service).replace('.', '/'),
                                                                  "org.chitra.Library", "Link");
            message << source << id;
            return caller.asyncCall(message, 30000);
        };
        const auto answer = [&](const QDBusPendingCall &call) {
            const QDBusPendingReply<QString> reply = call;
            if (!QTest::qWaitFor([&] { return reply.isFinished(); }, 30000) || reply.isError())
                return QJsonObject{{"failed", reply.error().message()}};
            return QJsonDocument::fromJson(reply.value().toUtf8()).object();
        };
        for (const char *id : {"hid", "del", "nope"})
            QCOMPARE(answer(link("icloud", id)), (QJsonObject{{"error", "no such photo"}}));
        const QJsonObject refused{{"error", "not something Chitra can make a link for"}};
        QCOMPARE(answer(link("icloud_shared", "huge")), refused);
        QCOMPARE(answer(link("icloud", "")), refused);
        QCOMPARE(asked(), QStringList());
        QCOMPARE(answer(link("icloud", "huge")),
                 (QJsonObject{{"url", "https://links.example/huge"}, {"size", 6000000000LL}, {"expires", 1798062180}}));
        QCOMPARE(answer(link("icloud", "bad")), (QJsonObject{{"error", "record gone"}}));
        QCOMPARE(asked(), (QStringList{"huge", "bad"}));

        auto mcp = chitraCli({"mcp"});
        int id = 0;
        const auto ask = [&](const QString &method, const QJsonObject &params) {
            mcp->write(QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", ++id}, {"method", method}, {"params", params}})
                           .toJson(QJsonDocument::Compact) + '\n');
            if (!QTest::qWaitFor([&] { return mcp->canReadLine(); }, 30000))
                return QJsonObject();
            return QJsonDocument::fromJson(mcp->readLine()).object().value("result").toObject();
        };
        const auto get = [&](const QJsonArray &ids) {
            return ask("tools/call", {{"name", "get"}, {"arguments", QJsonObject{{"ids", ids}, {"size", "original"}}}});
        };
        QVERIFY(!ask("initialize", {{"protocolVersion", "2025-11-25"}}).isEmpty());
        const QDir originals(options.cacheDir + "/originals");
        const auto cached = [&] { return originals.entryList(QDir::Files, QDir::Name); };
        QSignalSpy requested(&running, &SingleInstance::downloadRequested);

        // A large video: the link, and no download.
        const QStringList before = cached();
        const QJsonObject huge{{"id", "huge"}, {"size", "original"}, {"bytes", 6000000000LL},
                               {"name", "20260710-000000_IMG_2.MOV"}, {"url", "https://links.example/huge"},
                               {"expires", "2026-12-23T21:43:00Z"}};
        QJsonObject result = get({"huge"});
        QCOMPARE(result.value("structuredContent").toObject(),
                 (QJsonObject{{"files", QJsonArray()}, {"missing", QJsonArray()}, {"not_found", QJsonArray()},
                              {"too_large", QJsonArray{huge}}}));
        QCOMPARE(result.value("content").toArray().size(), 1); // no resource_link
        QCOMPARE(requested.size(), 0);
        QCOMPARE(cached(), before);

        // A video that fits is downloaded and returned; a photo is found too large only then.
        result = get({"huge", "clip", "raw"}).value("structuredContent").toObject();
        QCOMPARE(result.value("missing").toArray(), QJsonArray());
        QCOMPARE(result.value("files").toArray().size(), 1);
        const QJsonObject clip = result.value("files").toArray().at(0).toObject();
        QCOMPARE(clip.value("id").toString(), QStringLiteral("clip"));
        QCOMPARE(clip.value("bytes").toInt(), 19);
        QVERIFY(!clip.contains("url"));
        QCOMPARE(fixtures::readFile(originals.filePath("clip.mov")), QByteArray("downloaded original"));
        QCOMPARE(result.value("too_large").toArray(),
                 (QJsonArray{huge, QJsonObject{{"id", "raw"}, {"size", "original"}, {"bytes", 52428801},
                                               {"name", "20260710-000000_IMG_5.DNG"},
                                               {"url", "https://links.example/raw"}}}));
        QStringList downloads;
        for (const QList<QVariant> &request : std::as_const(requested))
            downloads << request.at(1).toString();
        QCOMPARE(downloads, (QStringList{"clip", "raw"}));
        // "huge" was asked for again once the others were downloaded: its link is minutes old by then.
        QCOMPARE(asked(), (QStringList{"huge", "bad", "huge", "huge", "clip", "huge", "raw"}));

        // Hidden while `get` asks for the next video's link: its own link, already in hand, is not sent.
        chitra::CatalogDb db(options.dataDir + "/catalog.db");
        QVERIFY(db.open());
        const auto hidden = [&db](const char *id, int value) {
            const QByteArray sql = QStringLiteral("UPDATE assets SET is_hidden = %1 WHERE asset_id = '%2'")
                                       .arg(value).arg(QLatin1String(id)).toUtf8();
            return sqlite3_exec(db.handle(), sql.constData(), nullptr, nullptr, nullptr) == SQLITE_OK;
        };
        const auto hide = connect(&running, &SingleInstance::linkRequested, this, [&](const QString &, const QString &photo) {
            if (photo == QLatin1String("big"))
                hidden("huge", 1);
        });
        result = get({"huge", "big"}).value("structuredContent").toObject();
        QObject::disconnect(hide);
        QCOMPARE(result.value("not_found").toArray(), QJsonArray{"huge"});
        QCOMPARE(result.value("too_large").toArray().size(), 1);
        QCOMPARE(result.value("too_large").toArray().at(0).toObject().value("id").toString(), QStringLiteral("big"));
        QVERIFY(hidden("huge", 0));
        mcp->closeWriteChannel();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*mcp), 15000);

        // A lower limit (#504): a video under 50 MiB but over it comes as a link, not downloaded.
        {
            auto low = chitraCli({"mcp", "--max-read-mb", "1"});
            const auto askLow = [&](const QByteArray &request) {
                low->write(request + '\n');
                if (!QTest::qWaitFor([&] { return low->canReadLine(); }, 30000))
                    return QJsonObject();
                return QJsonDocument::fromJson(low->readLine()).object().value("result").toObject();
            };
            QVERIFY(!askLow("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                            "\"params\":{\"protocolVersion\":\"2025-11-25\"}}").isEmpty());
            const qsizetype downloadsBefore = requested.size();
            const QJsonObject mid =
                askLow("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"get\","
                       "\"arguments\":{\"ids\":[\"mid\"],\"size\":\"original\"}}}");
            QCOMPARE(mid.value("structuredContent").toObject().value("too_large").toArray(),
                     (QJsonArray{QJsonObject{{"id", "mid"}, {"size", "original"}, {"bytes", 2097152},
                                             {"name", "20260710-000000_IMG_10.MOV"},
                                             {"url", "https://links.example/mid"}}}));
            QCOMPARE(mid.value("content").toArray().size(), 1); // no resource_link
            QCOMPARE(requested.size(), downloadsBefore);
            low->closeWriteChannel();
            QTRY_VERIFY_WITH_TIMEOUT(ended(*low), 15000);
        }

        // Hidden while iCloud is asked: the app keeps the link that comes back.
        const QDBusPendingCall late = link("icloud", "late");
        QTRY_COMPARE_WITH_TIMEOUT(asked().last(), QStringLiteral("late"), 15000);
        QVERIFY(hidden("late", 1));
        QVERIFY(QFile(m_dataHome.filePath("link-release")).open(QIODevice::WriteOnly));
        QCOMPARE(answer(late), (QJsonObject{{"error", "no such photo"}}));

        // Signed out while a link is awaited, and after.
        const QDBusPendingCall waiting = link("icloud", "stuck");
        QTRY_COMPARE_WITH_TIMEOUT(asked().last(), QStringLiteral("stuck"), 15000);
        backend.signOut();
        QCOMPARE(answer(waiting), (QJsonObject{{"error", "Chitra went offline or signed out of iCloud"}}));
        QCOMPARE(answer(link("icloud", "huge")), (QJsonObject{{"error", "Chitra is offline or signed out of iCloud"}}));
        QCOMPARE(asked().last(), QStringLiteral("stuck"));
    }

    // While no app runs, `export` and `get` download by themselves (#500).
    void commandsDownloadWithoutTheApp() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(!SingleInstance::isRunning());
        auto process = exportOriginals({"ok", "bad", "next1"});
        QCOMPARE(finish(*process), 3);
        QVERIFY(sidecarsGone()); // as soon as the command is
        const QJsonObject result = output(*process);
        QCOMPARE(exportedIds(result), (QStringList{"next1", "ok"}));
        QCOMPARE(reasons(result), QStringList{"bad: record gone"});
        for (const QJsonValue &file : result.value("exported").toArray())
            QCOMPARE(fixtures::readFile(file.toObject().value("file").toString()),
                     "original of " + file.toObject().value("id").toString().toUtf8());
        const QStringList did = journal();
        // One sidecar, which was asked for the downloads only.
        QCOMPARE(did.mid(0, 4), (QStringList{"arrive downloads-only", "start", "command hello", "command auth_resume"}));
        QCOMPARE(did.filter("command ").size(), 6);
        QCOMPARE(did.filter("command fetch_assets").size(), 3);
        QCOMPARE(did.mid(did.size() - 2), (QStringList{"command shutdown", "stop"}));

        // What is cached needs no sidecar.
        process = exportOriginals({"ok"});
        QCOMPARE(finish(*process), 0);
        QCOMPARE(journal(), did);

        // The same through `chitra mcp`, which lives on; a large video comes as a link.
        QVERIFY(QFile::remove(m_dataHome.filePath("journal")));
        auto mcp = fetchingCli({"mcp"}, fetchSidecarPath());
        const auto get = [&](const QByteArray &ids) {
            mcp->write("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"get\","
                       "\"arguments\":{\"ids\":[" + ids + "],\"size\":\"original\"}}}\n");
            if (!QTest::qWaitFor([&] { return mcp->canReadLine(); }, 30000))
                return QJsonObject();
            return QJsonDocument::fromJson(mcp->readLine()).object().value("result").toObject()
                .value("structuredContent").toObject();
        };
        mcp->write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-11-25\"}}\n");
        QVERIFY(QTest::qWaitFor([&] { return mcp->canReadLine(); }, 30000));
        mcp->readLine();
        QJsonObject got = get("\"next2\"");
        QCOMPARE(got.value("files").toArray().size(), 1);
        QCOMPARE(got.value("files").toArray().at(0).toObject().value("bytes").toInt(), int(strlen("original of next2")));
        QVERIFY(sidecarsGone());
        got = get("\"huge\"");
        QCOMPARE(got.value("too_large").toArray().at(0).toObject().value("url").toString(), QStringLiteral("https://links.example/huge"));
        QVERIFY(sidecarsGone());
        QVERIFY(oneAtATime(2));
        QCOMPARE(journal().filter("command fetch_assets"), QStringList{"command fetch_assets next2"}); // not the large one
        QCOMPARE(mcp->state(), QProcess::Running);
        mcp->closeWriteChannel();
        QCOMPARE(finish(*mcp), 0);
    }

    // Whatever only the user can solve is said once, for all the photos, and not tried again.
    void commandsSayWhatOnlyTheUserCanDo_data() {
        QTest::addColumn<QByteArray>("auth");
        QTest::addColumn<QString>("reason");
        const QString open = "open Chitra on the computer that has this library";
        QTest::newRow("no sign-in") << QByteArray("needs_login") << "not signed in to iCloud: " + open + " and sign in";
        QTest::newRow("expired") << QByteArray("session_expired") << "the iCloud sign-in has expired: " + open + " and sign in again";
        QTest::newRow("code") << QByteArray("needs_2fa") << "iCloud asks for a verification code: " + open + " and sign in again";
        QTest::newRow("adp") << QByteArray("adp_blocked")
                             << "Advanced Data Protection blocks access to iCloud: " + open + ", which says what to change";
        QTest::newRow("other account") << QByteArray("account_mismatch")
                                       << "the library belongs to another Apple Account than the one signed in: " + open;
        QTest::newRow("no network") << QByteArray("offline") << "iCloud could not be reached, or chitra-sync stopped";
        QTest::newRow("crash") << QByteArray("crash") << "iCloud could not be reached, or chitra-sync stopped";
    }
    void commandsSayWhatOnlyTheUserCanDo() {
        QFETCH(QByteArray, auth);
        QFETCH(QString, reason);
        QVERIFY(makeFetchLibrary());
        QVERIFY(mark("auth", auth));
        auto process = exportOriginals({"ok", "next1", "next2"});
        QCOMPARE(finish(*process), 3);
        QCOMPARE(reasons(output(*process)), (QStringList{"ok: " + reason, "next1: " + reason, "next2: " + reason}));
        QCOMPARE(journal().filter("command auth_resume").size(), 1);
        QCOMPARE(journal().filter("command fetch_assets").size(), 0);
        QVERIFY(sidecarsGone());

        QVERIFY(QFile::remove(m_dataHome.filePath("journal")));
        auto mcp = fetchingCli({"mcp"}, fetchSidecarPath());
        mcp->write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-11-25\"}}\n"
                   "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"get\","
                   "\"arguments\":{\"ids\":[\"huge\",\"ok\"],\"size\":\"original\"}}}\n");
        mcp->closeWriteChannel();
        QCOMPARE(finish(*mcp), 0);
        mcp->readLine();
        const QJsonObject got = QJsonDocument::fromJson(mcp->readLine()).object().value("result").toObject()
                                    .value("structuredContent").toObject();
        QCOMPARE(reasons(got), (QStringList{"huge: " + reason, "ok: " + reason}));
        QCOMPARE(journal().filter("command auth_resume").size(), 1);
        QVERIFY(sidecarsGone());
    }

    // The app starts while one command downloads and another waits for it.
    void theAppStartsDuringACommandsDownload() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(mark("hold"));
        auto first = exportOriginals({"held1", "held2", "next1", "next2"});
        QTRY_COMPARE_WITH_TIMEOUT(journal().filter("command fetch_assets").size(), 2, 15000);
        auto second = exportOriginals({"ok"}, "out2");
        QTRY_COMPARE_WITH_TIMEOUT(journal().filter("arrive").size(), 2, 15000);

        SingleInstance running;
        QSignalSpy asked(&running, &SingleInstance::downloadRequested);
        QVERIFY(running.claim());
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        QVERIFY(options.dataDir.startsWith(m_dataHome.path()) && options.cacheDir.startsWith(m_dataHome.path()));
        options.sessionDir = m_dataHome.filePath("session");
        options.syncExecutable = fetchSidecarPath();
        options.autoStartICloud = true;
        chitra::Backend backend(options);
        backend.serve(&running);
        // The app is up, with its library, while its sidecar waits its turn.
        QTRY_VERIFY_WITH_TIMEOUT(journal().contains("arrive app"), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.totalCount() > 0, 15000);
        QCOMPARE(backend.authState(), QStringLiteral("resuming"));
        // The one that waited has the app do it, and leaves the queue.
        QTRY_VERIFY_WITH_TIMEOUT(journal().contains("leave"), 15000);
        QCOMPARE(journal().filter(QRegularExpression("^start$")).size(), 1);

        QVERIFY(QFile::remove(m_dataHome.filePath("hold")));
        QTRY_VERIFY_WITH_TIMEOUT(ended(*first) && ended(*second), 30000);
        QCOMPARE(first->exitCode(), 0);
        QCOMPARE(exportedIds(output(*first)), (QStringList{"held1", "held2", "next1", "next2"}));
        QCOMPARE(second->exitCode(), 0);
        QCOMPARE(exportedIds(output(*second)), QStringList{"ok"});
        QCOMPARE(backend.authState(), QStringLiteral("authenticated"));
        QStringList fromApp;
        for (const QList<QVariant> &request : std::as_const(asked))
            fromApp << request.at(1).toString();
        fromApp.sort();
        QCOMPARE(fromApp, (QStringList{"next1", "next2", "ok"})); // nothing is downloaded twice
        QCOMPARE(journal().filter("downloaded original").size(), 5);
        const QStringList did = journal();
        QVERIFY(did.indexOf("stop") < did.lastIndexOf("start"));
        QCOMPARE(did.count("start"), 2);
    }

    void twoCommandsQueue() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(mark("hold"));
        auto first = exportOriginals({"held1"});
        QTRY_COMPARE_WITH_TIMEOUT(journal().filter("command fetch_assets").size(), 1, 15000);
        auto second = exportOriginals({"ok"}, "out2");
        QTRY_COMPARE_WITH_TIMEOUT(journal().filter("arrive").size(), 2, 15000);
        QVERIFY(QFile::remove(m_dataHome.filePath("hold")));
        QCOMPARE(finish(*first), 0);
        QCOMPARE(finish(*second), 0);
        QCOMPARE(exportedIds(output(*second)), QStringList{"ok"});
        QVERIFY(oneAtATime(2));
        QVERIFY(sidecarsGone());
    }

    // A command that is killed takes its sidecar with it, and one that gives up stops it.
    void nothingIsLeftOfACommandThatIsCutShort() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(mark("hold"));
        auto process = exportOriginals({"held1"});
        QTRY_COMPARE_WITH_TIMEOUT(journal().filter("command fetch_assets").size(), 1, 15000);
        process->kill();
        QVERIFY(process->waitForFinished(15000));
        QTRY_VERIFY_WITH_TIMEOUT(sidecarsGone(), 15000);

        // Whether or not its sidecar has got as far as the download by then.
        process = fetchingCli({"export", "held1", "--to", m_dataHome.filePath("out"), "--size", "original", "--json",
                               "--timeout", "2"}, fetchSidecarPath());
        QCOMPARE(finish(*process), 3);
        QVERIFY(sidecarsGone());
        QCOMPARE(reasons(output(*process)), QStringList{"held1: timed out waiting for the download"});
    }

    void aLibraryThatCantBeLockedIsSaid() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(mark("auth", "not_lockable"));
        auto process = exportOriginals({"ok"});
        QCOMPARE(finish(*process), 3);
        QCOMPARE(reasons(output(*process)), QStringList{
            "ok: files can't be locked where the library is stored, so only Chitra itself can download: "
            "open Chitra on the computer that has this library"});
        QVERIFY(sidecarsGone());
    }

    // Nothing waits on for an app that never answers: `chitra mcp` runs for weeks.
    void aStalledAppsCallsAreGivenUp() {
        QProcess app;
        app.start(QCoreApplication::applicationFilePath(), {"--stall"});
        QVERIFY2(app.waitForReadyRead(15000), qPrintable(status(app)));
        QCOMPARE(app.readAllStandardOutput(), QByteArray("claimed\n"));
        chitra::query::CachedFile file;
        file.id = "ok";
        file.source = "icloud";
        std::weak_ptr<int> waiting;
        const auto download = [&](const chitra::query::CachedFile &wanted, chitra::CacheTier tier, QObject *owner,
                                  const std::function<void(const QString &)> &ended) {
            const auto call = std::make_shared<int>();
            waiting = call;
            cli::appDownload(wanted, tier, owner, [call, ended](const QString &error) { ended(error); });
        };
        const cli::Downloads end = cli::downloadFiles({file}, chitra::CacheTier::Original, 1,
                                                      [](const auto &, const QString &) { return true; }, -1, download);
        QCOMPARE(end, cli::Downloads::TimedOut);
        QVERIFY(waiting.expired());
        app.closeWriteChannel();
        QCOMPARE(finish(app), 0);
    }

    // What `get` answers with can be read, however full the cache is; the rest makes room.
    void theCacheLimitSparesWhatGetReturns() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(QDir().mkpath(m_dataHome.filePath("config/chitra")));
        QVERIFY(mark("config/chitra/config.toml", "[cache]\nlimit_gb = 0.000000001\n")); // one byte
        const auto removeConfig = qScopeGuard([&] { QFile::remove(m_dataHome.filePath("config/chitra/config.toml")); });
        for (const char *file : {"cache/chitra/originals/old.heic", "cache/chitra/thumbs/old.jpg", "cache/chitra/thumbs/here.jpg"}) {
            QVERIFY(QDir().mkpath(QFileInfo(m_dataHome.filePath(file)).path()));
            QVERIFY(mark(file, "cached before"));
        }
        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open());
            // Thumbnails of the newest year always stay: these are of an earlier one.
            QCOMPARE(sqlite3_exec(db.handle(), "UPDATE assets SET local_day = 20200101 WHERE asset_id != 'ok'", nullptr, nullptr, nullptr), SQLITE_OK);
            QVERIFY(db.recordCacheEntry("cs-next1", chitra::CacheTier::Original, "originals/old.heic", 13, 1));
            QVERIFY(db.recordCacheEntry("icloud|bad", chitra::CacheTier::Thumb, "thumbs/old.jpg", 13, 1));
            QVERIFY(db.recordCacheEntry("icloud|held1", chitra::CacheTier::Thumb, "thumbs/here.jpg", 13, 1));
        }
        auto mcp = fetchingCli({"mcp"}, fetchSidecarPath());
        const auto ask = [&](const char *method, const QJsonObject &params) {
            mcp->write(QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", 1}, {"method", method}, {"params", params}})
                           .toJson(QJsonDocument::Compact) + '\n');
            if (!QTest::qWaitFor([&] { return mcp->canReadLine(); }, 30000))
                return QJsonObject();
            return QJsonDocument::fromJson(mcp->readLine()).object().value("result").toObject();
        };
        QVERIFY(!ask("initialize", {{"protocolVersion", "2025-11-25"}}).isEmpty());
        const auto readBack = [&](const QJsonArray &ids, const char *size) {
            const QJsonArray files = ask("tools/call", {{"name", "get"}, {"arguments", QJsonObject{{"ids", ids}, {"size", size}}}})
                                         .value("structuredContent").toObject().value("files").toArray();
            QStringList read;
            for (const QJsonValue &file : files)
                read << QString::fromUtf8(QByteArray::fromBase64(
                    ask("resources/read", {{"uri", file.toObject().value("uri")}}).value("contents").toArray().at(0)
                        .toObject().value("blob").toString().toLatin1()));
            return read;
        };
        QCOMPARE(readBack({"next2", "held1"}, "thumb"), (QStringList{"original of next2", "cached before"}));
        QCOMPARE(readBack({"next2"}, "original"), QStringList{"original of next2"});
        QVERIFY(!QFile::exists(m_dataHome.filePath("cache/chitra/thumbs/old.jpg")));
        QVERIFY(!QFile::exists(m_dataHome.filePath("cache/chitra/originals/old.heic")));
        mcp->closeWriteChannel();
        QCOMPARE(finish(*mcp), 0);
    }

    // While the user's limit can't be read, nothing is removed under another one.
    void anUnknownCacheLimitRemovesNothing() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(QDir().mkpath(m_dataHome.filePath("config/chitra")));
        QVERIFY(mark("config/chitra/config.toml", "[cache]\nlimit_gb = 0.00001\n# \xff\n")); // not UTF-8
        QVERIFY(QDir().mkpath(m_dataHome.filePath("cache/chitra/originals")));
        QVERIFY(mark("cache/chitra/originals/old.heic", QByteArray(20000, 'x')));
        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.recordCacheEntry("cs-next1", chitra::CacheTier::Original, "originals/old.heic", 20000, 1));
        }
        auto process = exportOriginals({"ok"});
        QCOMPARE(finish(*process), 0);
        QVERIFY(QFile::exists(m_dataHome.filePath("cache/chitra/originals/old.heic")));
        QVERIFY(QFile::remove(m_dataHome.filePath("config/chitra/config.toml")));
    }

    // The user's cache limit holds for what a command downloads, too.
    void aCommandsDownloadsKeepTheCacheLimit() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(QDir().mkpath(m_dataHome.filePath("config/chitra")));
        QVERIFY(mark("config/chitra/config.toml", "[cache]\nlimit_gb = 0.00001\n")); // 10.7 kB
        const QString old = m_dataHome.filePath("cache/chitra/originals/old.heic");
        QVERIFY(QDir().mkpath(QFileInfo(old).path()));
        QVERIFY(mark("cache/chitra/originals/old.heic", QByteArray(20000, 'x')));
        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.recordCacheEntry("cs-next1", chitra::CacheTier::Original, "originals/old.heic", 20000, 1));
        }
        auto process = exportOriginals({"ok"});
        QCOMPARE(finish(*process), 0);
        QVERIFY(!QFile::exists(old));
        QVERIFY(QFile::exists(m_dataHome.filePath("cache/chitra/originals/ok.heic")));
        QVERIFY(QFile::remove(m_dataHome.filePath("config/chitra/config.toml")));
    }

    // `chitra index --fetch` against a running app: this process, with a scripted sidecar whose
    // cache only ever holds the 50 newest medium sizes. The worker's models are stand-ins.
    void indexFetchesLargerImagesAndReadsThem() {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto restore = qScopeGuard([names = QList<QByteArray>{"XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME"},
                                          values = QList<QByteArray>{qgetenv("XDG_DATA_HOME"), qgetenv("XDG_CACHE_HOME"),
                                                                     qgetenv("XDG_CONFIG_HOME")}] {
            for (qsizetype i = 0; i < names.size(); ++i)
                values.at(i).isNull() ? qunsetenv(names.at(i)) : qputenv(names.at(i), values.at(i));
            qunsetenv("CHITRA_INDEX_WORKER");
        });
        qputenv("XDG_DATA_HOME", home.path().toUtf8());
        qputenv("XDG_CACHE_HOME", home.filePath("cache").toUtf8());
        qputenv("XDG_CONFIG_HOME", home.filePath("config").toUtf8());
        qputenv("CHITRA_INDEX_WORKER", "python3 \"" CHITRA_SOURCE_DIR "/tests/index_worker.py\"");
        const QString cacheDir = home.filePath("cache/chitra");
        QVERIFY(QDir().mkpath(home.filePath("chitra")) && QDir().mkpath(cacheDir + "/thumb") && QDir().mkpath(cacheDir + "/display"));

        // 60 photos of documents with only a thumbnail cached, p59 the newest. "bad" is newer still, "slow" newest.
        QStringList ids;
        for (int i = 0; i < 60; ++i)
            ids << QStringLiteral("p%1").arg(i, 2, 10, QLatin1Char('0'));
        ids << QStringLiteral("bad") << QStringLiteral("slow");
        const auto writeFile = [](const QString &path, const QByteArray &data) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
        };
        {
            chitra::CatalogDb db(home.filePath("chitra/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (const QString &id : std::as_const(ids)) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = id;
                a.filename = QStringLiteral("IMG.HEIC");
                a.captureEpochMs = 1783641600000LL + assets.size() * 1000;
                a.localDay = 20260710;
                a.width = a.height = 400;
                assets.push_back(a);
                QVERIFY(writeFile(cacheDir + "/thumb/" + id, "0 0 0 1\nblurry"));
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            for (const QString &id : std::as_const(ids))
                QVERIFY(db.recordCacheEntry("icloud|" + id, chitra::CacheTier::Thumb, "thumb/" + id, 1, 1));
        }
        const QString sidecar = home.filePath("fake-sync");
        QVERIFY(writeFile(sidecar, "#!/usr/bin/env python3\n"
                                   "import json, os, sys\n"
                                   "folder = os.path.join(os.environ['XDG_CACHE_HOME'], 'chitra', 'display')\n"
                                   "kept = []\n"
                                   "def emit(**obj):\n"
                                   "    print(json.dumps(obj), flush=True)\n"
                                   "for line in sys.stdin:\n"
                                   "    msg = json.loads(line)\n"
                                   "    cmd = msg.get('cmd')\n"
                                   "    if cmd == 'hello':\n"
                                   "        emit(event='hello', id=msg.get('id'), ok=True)\n"
                                   "    elif cmd == 'auth_resume':\n"
                                   "        emit(event='auth_state', state='authenticated', apple_id='test@example.com', hint='')\n"
                                   "    elif cmd == 'fetch_assets' and msg['tier'] == 'display':\n"
                                   "        for aid in msg['asset_ids']:\n"
                                   "            asset = dict(source_id='icloud', asset_id=aid, tier='display')\n"
                                   "            if aid == 'bad':\n"
                                   "                emit(event='asset_failed', reason='record gone', **asset)\n"
                                   "            elif aid != 'slow':\n"
                                   "                with open(os.path.join(folder, aid), 'w') as f:\n"
                                   "                    f.write('0 0 0 1\\nfineprint')\n"
                                   "                kept.append(aid)\n"
                                   "                if len(kept) > 50:\n"
                                   "                    os.remove(os.path.join(folder, kept.pop(0)))\n"
                                   "                emit(event='asset_ready', cache_key='icloud|' + aid, rel_path='display/' + aid, **asset)\n"
                                   "    elif cmd == 'shutdown':\n"
                                   "        break\n"));
        QVERIFY(QFile::setPermissions(sidecar, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        const auto lastLine = [](QProcess &process) {
            return QJsonDocument::fromJson(process.readAllStandardOutput().trimmed().split('\n').last()).object();
        };
        const auto readFrom = [&](const QString &id) {
            auto process = chitraCli({"info", id, "--ocr", "--json"});
            process->waitForFinished(15000);
            return lastLine(*process).value("assets").toArray().at(0)["ocr_read_from"].toString();
        };

        // No app: the index is built, and that is a success.
        auto process = chitraCli({"index", "--fetch", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->exitCode(), 0);
        QJsonObject result = lastLine(*process);
        QCOMPARE(result.value("event").toString(), QStringLiteral("fetch_done"));
        QCOMPARE(result.value("outcome").toString(), QStringLiteral("app_not_running"));
        QCOMPARE(result.value("remaining").toInt(), 62);

        SingleInstance running;
        QVERIFY(running.claim());
        QSignalSpy requested(&running, &SingleInstance::downloadRequested);
        QSignalSpy gone(&running, &SingleInstance::callerGone);
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        QVERIFY(options.dataDir.startsWith(home.path()) && options.cacheDir.startsWith(home.path()));
        options.sessionDir = home.filePath("session");
        options.syncExecutable = sidecar;
        options.autoStartICloud = true;
        chitra::Backend backend(options);
        backend.serve(&running);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);

        // Without the flag nothing is asked for; the summary says what it would do.
        process = chitraCli({"index"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        const QByteArray summary = process->readAllStandardOutput();
        QVERIFY2(summary.contains("62 could be read better") && summary.contains("--fetch"), summary.constData());
        QCOMPARE(requested.size(), 0);

        // Stopped while "slow" is awaited: what arrived is kept, and the app hears of it.
        process = chitraCli({"index", "--fetch", "--fetch-limit", "3", "--json"});
        QTRY_COMPARE_WITH_TIMEOUT(requested.size(), 3, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(cacheDir + "/display/p59"), 15000);
        process->terminate();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 130);
        QCOMPARE(lastLine(*process).value("error")["code"].toString(), QStringLiteral("cancelled"));
        QTRY_COMPARE_WITH_TIMEOUT(gone.size(), 1, 15000);

        // The newest first, no more than the limit, and a failure is counted, not fatal.
        chitra::CatalogDb db(home.filePath("chitra/catalog.db"));
        QVERIFY(db.open());
        QCOMPARE(sqlite3_exec(db.handle(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'slow'", nullptr, nullptr, nullptr), SQLITE_OK);
        requested.clear();
        process = chitraCli({"index", "--fetch", "--fetch-limit", "3", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->exitCode(), 0);
        QStringList asked;
        for (const QList<QVariant> &request : std::as_const(requested))
            asked << request.at(1).toString() + ' ' + request.at(2).toString();
        QCOMPARE(asked, (QStringList{"bad display", "p58 display", "p57 display"})); // the build itself read p59
        result = lastLine(*process);
        QCOMPARE(result.value("outcome").toString(), QStringLiteral("done"));
        QCOMPARE(result.value("fetched").toInt(), 2);
        QCOMPARE(result.value("read").toInt(), 2);
        QCOMPARE(result.value("failed").toInt(), 1);
        QCOMPARE(result.value("failures").toArray().at(0)["reason"].toString(), QStringLiteral("record gone"));
        QCOMPARE(result.value("remaining").toInt(), 58);
        QCOMPARE(readFrom("p57"), QStringLiteral("medium"));
        QCOMPARE(readFrom("p56"), QStringLiteral("thumb"));

        // More than the cache can hold: each batch is read before the next replaces it.
        process = chitraCli({"index", "--fetch", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 60000);
        QCOMPARE(process->exitCode(), 0);
        // #535: how many larger images have arrived is said for each, not only once a batch is read.
        const QByteArray lines = process->readAllStandardOutput().trimmed();
        QList<int> arrived, each;
        for (const QByteArray &line : lines.split('\n')) {
            const QJsonObject event = QJsonDocument::fromJson(line).object();
            if (event["event"] == "progress" && event["stage"] == "fetch")
                arrived << event["done"].toInt();
        }
        for (int i = 1; i <= 58; ++i) // the 57, and "bad"
            each << i;
        QCOMPARE(arrived, each);
        result = QJsonDocument::fromJson(lines.split('\n').last()).object();
        QCOMPARE(result.value("fetched").toInt(), 57);
        QCOMPARE(result.value("read").toInt(), 57);
        QCOMPARE(result.value("remaining").toInt(), 1); // "bad"

        // Signed out: said once, and still a success.
        backend.signOut();
        requested.clear();
        process = chitraCli({"index", "--fetch"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->exitCode(), 0);
        const QByteArray text = process->readAllStandardOutput();
        QCOMPARE(text.count("offline or signed out"), 1);
        QCOMPARE(requested.size(), 1);
    }

    // Photos the app has only a preview of: too small to read, or to find faces in.
    void indexFetchesLargerImagesOfPhotosWithOnlyAPreview() {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto restore = qScopeGuard([names = QList<const char *>{"XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME"},
                                          values = QList<QByteArray>{qgetenv("XDG_DATA_HOME"), qgetenv("XDG_CACHE_HOME"),
                                                                     qgetenv("XDG_CONFIG_HOME")}] {
            for (qsizetype i = 0; i < names.size(); ++i)
                values.at(i).isNull() ? qunsetenv(names.at(i)) : qputenv(names.at(i), values.at(i));
            qunsetenv("CHITRA_INDEX_WORKER");
            qunsetenv("CHITRA_INDEX_MODEL");
        });
        qputenv("XDG_DATA_HOME", home.path().toUtf8());
        qputenv("XDG_CACHE_HOME", home.filePath("cache").toUtf8());
        qputenv("XDG_CONFIG_HOME", home.filePath("config").toUtf8());
        qputenv("CHITRA_INDEX_WORKER", "python3 \"" CHITRA_SOURCE_DIR "/tests/index_worker.py\"");
        qputenv("CHITRA_INDEX_MODEL", "fake 1 4");
        const QDir cache(home.filePath("cache/chitra"));
        QVERIFY(QDir().mkpath(home.filePath("chitra")) && cache.mkpath("files"));
        const auto writeFile = [](const QString &path, const QByteArray &data) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
        };

        // Oldest first. "text" and "read" hold text, "read" in a thumbnail; the others have a face, but
        // iCloud has no data for "empty", and there is no image of "nothing".
        const QStringList ids{"nothing", "face0", "face1", "face2", "empty", "text0", "text1", "read"};
        {
            chitra::CatalogDb db(home.filePath("chitra/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (const QString &id : ids) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = id;
                a.filename = QStringLiteral("IMG.HEIC");
                a.captureEpochMs = 1783641600000LL + assets.size() * 1000;
                a.localDay = 20260710;
                a.width = a.height = 400;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            for (const QString &id : ids.mid(1)) {
                const bool text = id.startsWith("text") || id == "read";
                QVERIFY(writeFile(cache.filePath("files/" + id), text ? "0 0 0 1\nblurry" : "1 0 0 0"));
                QVERIFY(db.recordCacheEntry("icloud|" + id, id == "read" ? chitra::CacheTier::Thumb : chitra::CacheTier::Preview,
                                            "files/" + id, 1, 1));
            }
        }
        const QString sidecar = home.filePath("fake-sync");
        QVERIFY(writeFile(sidecar, "#!/usr/bin/env python3\n"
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
                                   "    elif cmd == 'fetch_assets' and msg.get('priority') == 'export':\n"
                                   "        for aid in msg['asset_ids']:\n"
                                   "            tier = msg['tier']\n"
                                   "            asset = dict(source_id='icloud', asset_id=aid, tier=tier)\n"
                                   "            if aid == 'empty':\n"
                                   "                emit(event='asset_failed', reason='Download returned no data', **asset)\n"
                                   "                continue\n"
                                   "            rel = 'files/%s-%s' % (tier, aid)\n"
                                   "            with open(os.path.join(cache, rel), 'w') as f:\n"
                                   "                f.write('0 1 0 0\\nface 1 0 0 0' if aid.startswith('face') else '0 0 0 1\\nfineprint')\n"
                                   "            emit(event='asset_ready', cache_key='icloud|' + aid, rel_path=rel, **asset)\n"
                                   "    elif cmd == 'shutdown':\n"
                                   "        break\n"));
        QVERIFY(QFile::setPermissions(sidecar, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        SingleInstance running;
        QVERIFY(running.claim());
        QSignalSpy requested(&running, &SingleInstance::downloadRequested);
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        QVERIFY(options.dataDir.startsWith(home.path()) && options.cacheDir.startsWith(home.path()));
        options.sessionDir = home.filePath("session");
        options.syncExecutable = sidecar;
        options.autoStartICloud = true;
        chitra::Backend backend(options);
        backend.serve(&running);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);

        QByteArray output;
        const auto index = [&](const QStringList &flags) {
            requested.clear();
            auto process = chitraCli(QStringList{"index"} + flags);
            const bool done = QTest::qWaitFor([&] { return ended(*process); }, 30000);
            output = process->readAllStandardOutput();
            return done && process->exitCode() == 0;
        };
        const auto asked = [&] {
            QStringList all;
            for (const QList<QVariant> &request : std::as_const(requested))
                all << request.at(1).toString() + ' ' + request.at(2).toString();
            return all;
        };
        const auto fetchDone = [&] {
            QList<QJsonObject> events;
            for (const QByteArray &line : output.split('\n')) {
                if (const QJsonObject event = QJsonDocument::fromJson(line).object(); event["event"] == "fetch_done")
                    events << event;
            }
            return events;
        };

        // Without a flag, and with only the other one, nothing is asked for; the command to use is named.
        QVERIFY(index({}));
        QCOMPARE(asked(), QStringList());
        QVERIFY2(output.contains("2 seem to hold text but have only a small preview here: `chitra index --fetch`"), output.constData());
        QVERIFY2(output.contains("6 have only a preview too small to find faces in: `chitra index --fetch-thumbnails`"), output.constData());
        QVERIFY2(output.contains("1 have no thumbnail or preview") && !output.contains("are left"), output.constData());

        // Those that can't be read at all come before "read", which is newer.
        QVERIFY(index({"--fetch", "--fetch-limit", "2", "--json"}));
        QCOMPARE(asked(), (QStringList{"text1 display", "text0 display"}));
        QCOMPARE(fetchDone().size(), 1);
        QJsonObject result = fetchDone().first();
        QCOMPARE(result["size"].toString(), QStringLiteral("medium"));
        QCOMPARE(result["fetched"].toInt(), 2);
        QCOMPARE(result["read"].toInt(), 2);
        QCOMPARE(result["faces_read"].toInt(), 2);
        QCOMPARE(result["remaining"].toInt(), 1);
        auto search = chitraCli({"search", "--ocr", "fineprint", "--json"});
        QVERIFY(search->waitForFinished(15000));
        QCOMPARE(QJsonDocument::fromJson(search->readAllStandardOutput()).object()["total"].toInt(), 2);

        // Both: text first, the limit for each. One that has no data is reported and not asked for again.
        QVERIFY(index({"--fetch-thumbnails", "--fetch", "--make-way", "--fetch-limit", "3", "--json"}));
        QCOMPARE(asked(), (QStringList{"read index", "empty thumb", "face2 thumb", "face1 thumb"}));
        QCOMPARE(fetchDone().size(), 2);
        QCOMPARE(fetchDone().first()["remaining"].toInt(), 0);
        result = fetchDone().last();
        QCOMPARE(result["size"].toString(), QStringLiteral("thumb"));
        QCOMPARE(result["requested"].toInt(), 3);
        QCOMPARE(result["fetched"].toInt(), 2);
        QCOMPARE(result["faces_read"].toInt(), 2);
        QCOMPARE(result["faces_found"].toInt(), 2);
        QCOMPARE(result["failures"].toArray(), (QJsonArray{QJsonObject{{"id", "empty"}, {"reason", "Download returned no data"}}}));
        QCOMPARE(result["remaining"].toInt(), 2);

        QVERIFY(index({"--fetch-thumbnails"}));
        QCOMPARE(asked(), (QStringList{"empty thumb", "face0 thumb"}));
        QVERIFY2(output.contains("Downloaded thumbnails of 1 photos, read the text in 0 and found 1 faces in 1"), output.constData());
        QVERIFY2(output.contains("1 could not be downloaded (the first: Download returned no data)"), output.constData());
        // What they show was looked at again too, in the same runs: the cache may drop a thumbnail before the next one.
        QByteArray vectors;
        sqlite3 *indexDb = nullptr;
        const auto closeIndex = qScopeGuard([&] { sqlite3_close(indexDb); });
        QCOMPARE(sqlite3_open_v2(home.filePath("chitra/index.db").toUtf8().constData(), &indexDb, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_exec(indexDb, "SELECT asset_id || ' ' || rendition || ' ' || hex(vector) FROM embeddings "
                                       "WHERE asset_id LIKE 'face%' OR asset_id = 'empty' ORDER BY asset_id",
                              [](void *out, int, char **row, char **) { *static_cast<QByteArray *>(out) += QByteArray(row[0]) + '\n'; return 0; },
                              &vectors, nullptr), SQLITE_OK);
        QCOMPARE(vectors, QByteArray("empty preview 003C000000000000\nface0 thumb 0000003C00000000\n" // half floats
                                     "face1 thumb 0000003C00000000\nface2 thumb 0000003C00000000\n"));

        // Signed out: said once for both.
        chitra::CatalogDb db(home.filePath("chitra/catalog.db"));
        QVERIFY(db.open());
        QCOMPARE(sqlite3_exec(db.handle(), "DELETE FROM cache_entries WHERE tier = 'display'", nullptr, nullptr, nullptr), SQLITE_OK);
        QVERIFY(QFile::remove(home.filePath("chitra/index.db")));
        backend.signOut();
        QVERIFY(index({"--fetch", "--fetch-thumbnails"}));
        QCOMPARE(output.count("offline or signed out"), 1);
        QVERIFY(!requested.isEmpty() && asked().filter("thumb").isEmpty());
    }

    // A stand-in for uv, which `chitra index` starts its worker with: "text" lists one photo (or
    // hangs), and reading the downloaded image needs the GPU runtime first.
    void indexFetchStopsAndReportsLikeTheBuild() {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const auto restore = qScopeGuard([path = qgetenv("PATH"), data = qgetenv("XDG_DATA_HOME")] {
            qputenv("PATH", path);
            qputenv("XDG_DATA_HOME", data);
        });
        qputenv("PATH", home.path().toUtf8() + ':' + qgetenv("PATH"));
        qputenv("XDG_DATA_HOME", home.path().toUtf8());
        qunsetenv("CHITRA_INDEX_WORKER");
        QVERIFY(QDir().mkpath(home.filePath("chitra")));
        QVERIFY(chitra::CatalogDb(home.filePath("chitra/catalog.db")).open()); // no index without a library
        const QString log = home.filePath("log"), hang = home.filePath("hang");
        QFile uv(home.filePath("uv"));
        QVERIFY(uv.open(QIODevice::WriteOnly));
        uv.write("#!/usr/bin/env python3\n"
                 "import json, os, sys, time\n"
                 "args, home = sys.argv[1:], os.path.dirname(os.path.abspath(__file__))\n"
                 "with open(os.path.join(home, 'log'), 'a') as f:\n"
                 "    f.write(' '.join(a for a in args if '/' not in a) + '\\n')\n"
                 "def emit(**obj):\n"
                 "    print(json.dumps(obj), flush=True)\n"
                 "if 'larger' in args:\n"
                 "    if os.path.exists(os.path.join(home, 'hang')):\n"
                 "        time.sleep(60)\n"
                 "    print(json.dumps([{'source': 'icloud', 'id': 'p'}]))\n"
                 "elif '--photo=p' in args:\n"
                 "    emit(event='gpu_runtime_download')\n"
                 "    emit(event='warning', code='gpu_runtime', message='using the CPU')\n"
                 "    emit(event='start', stage='text', total=1)\n"
                 "    emit(event='progress', stage='text', done=1, total=1)\n"
                 "    emit(event='done', text={'read': 1, 'thumbnail_only': 0})\n"
                 "else:\n"
                 "    emit(event='done', provider=None, text={'read': 0, 'thumbnail_only': 1})\n");
        uv.close();
        QVERIFY(uv.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        SingleInstance running;
        QVERIFY(running.claim());
        connect(&running, &SingleInstance::downloadRequested, this,
                [](const QString &, const QString &, const QString &, const QString &,
                   const SingleInstance::DownloadAnswer &answer) { answer({}); });

        // Stopped while the photos are listed: at once, not when the list is there.
        QVERIFY(fixtures::readFile(log).isEmpty());
        QFile hanging(hang);
        QVERIFY(hanging.open(QIODevice::WriteOnly));
        auto process = chitraCli({"index", "--fetch", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(fixtures::readFile(log).contains("larger medium"), 30000);
        QVERIFY2(fixtures::readFile(log).contains("run --offline --script larger medium"), fixtures::readFile(log).constData());
        process->terminate();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 130);
        const QByteArray stopped = process->readAllStandardOutput();
        QCOMPARE(stopped.count("\"cancelled\""), 1);
        QVERIFY(hanging.remove());

        // What the second build has to say about the GPU runtime is passed on, once each, and how far it is.
        process = chitraCli({"index", "--fetch", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->exitCode(), 0);
        QStringList events;
        for (const QByteArray &line : process->readAllStandardOutput().trimmed().split('\n'))
        {
            const QJsonObject event = QJsonDocument::fromJson(line).object();
            events << (event.value("event").toString() + ' ' + event.value("stage").toString()).trimmed();
        }
        QCOMPARE(events, (QStringList{"done", "start fetch", "gpu_runtime_download", "warning", "start text", "progress text",
                                      "progress fetch", "fetch_done"}));
        process = chitraCli({"index", "--fetch"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        const QByteArray text = process->readAllStandardOutput();
        QVERIFY(text.contains("Installing the GPU runtime (about 2.4 GB, once)"));
        QVERIFY(!text.contains("Reading the text")); // a line for each batch says little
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

    // The built `chitra propose album` against a running app (#436): it waits for the user.
    void proposeAlbumWaitsForTheUsersAnswer() {
        QVERIFY(QFile::exists(sidecarPath()) || makeLibrary());
        QFile::remove(m_dataHome.filePath("album-commands"));
        SingleInstance running;
        QVERIFY(running.claim());
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        QVERIFY(options.dataDir.startsWith(m_dataHome.path()) && options.cacheDir.startsWith(m_dataHome.path()));
        options.sessionDir = m_dataHome.filePath("session");
        options.syncExecutable = sidecarPath();
        options.autoStartICloud = true;
        auto backend = std::make_unique<chitra::Backend>(options);
        backend->serve(&running);
        QTRY_VERIFY_WITH_TIMEOUT(backend->canAlbums(), 15000);
        auto *proposal = backend->albumProposal();
        QSignalSpy activated(&running, &SingleInstance::activateRequested);
        const auto written = [&] { return fixtures::readFile(m_dataHome.filePath("album-commands")).trimmed().split('\n'); };
        const auto json = [](QProcess &process) {
            return QJsonDocument::fromJson(process.readAllStandardOutput()).object();
        };

        // Create, with ids from standard input too.
        auto process = chitraCli({"propose", "album", "Alps & <b>", "ok", "-", "--json"});
        process->write("a/b+c=%|d\nmissing\n");
        process->closeWriteChannel();
        QTRY_VERIFY_WITH_TIMEOUT(proposal->asking(), 15000);
        QCOMPARE(activated.size(), 1); // the window comes forward
        QCOMPARE(proposal->photos().size(), 2);
        QCOMPARE(process->state(), QProcess::Running);

        // Another one meanwhile: refused at once, and the window isn't raised for it.
        auto second = chitraCli({"propose", "album", "Other", "bad", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*second), 15000);
        QCOMPARE(second->exitCode(), 1);
        QJsonObject result = json(*second);
        QCOMPARE(result.value("outcome").toString(), QString("unavailable"));
        QCOMPARE(result.value("reason").toString(), QString("busy"));
        QCOMPARE(activated.size(), 1);

        proposal->create();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 0);
        result = json(*process);
        QCOMPARE(result.value("outcome").toString(), QString("created"));
        QCOMPARE(result.value("album_id").toString(), QString("ALBUM"));
        QCOMPARE(result.value("title").toString(), QString("Alps & <b>"));
        QCOMPARE(result.value("requested").toInt(), 3);
        QCOMPARE(result.value("added").toInt(), 2);
        QCOMPARE(result.value("skipped").toArray(),
                 (QJsonArray{QJsonObject{{"id", "missing"}, {"reason", "no photo with this id"}}}));
        QCOMPARE(written(), (QList<QByteArray>{"album_create Alps & <b>", "album_add ok a/b+c=%|d"}));

        // Cancel.
        process = chitraCli({"propose", "album", "Alps", "ok"});
        QTRY_VERIFY_WITH_TIMEOUT(proposal->asking(), 15000);
        QByteArray said; // that it waits, once a refusal would have come
        QTRY_VERIFY_WITH_TIMEOUT((said += process->readAllStandardError()).contains("waiting for your answer"), 15000);
        proposal->cancel();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 3);
        QVERIFY(process->readAllStandardError().contains("cancelled"));

        // A refusal says so. (That it comes before the note is a matter of a second, so it isn't asserted.)
        process = chitraCli({"propose", "album", "Alps", "missing"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        const QByteArray refused = process->readAllStandardError();
        QVERIFY2(refused.contains("unavailable"), refused.constData());

        // No answer in time: the command ends, the question stays, and the user can still say yes.
        process = chitraCli({"propose", "album", "Later", "ok", "--timeout", "1", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 4);
        result = json(*process);
        QCOMPARE(result.value("outcome").toString(), QString("unanswered"));
        QVERIFY(result.value("message").toString().contains("still create or cancel"));
        QTRY_VERIFY(proposal->asking());
        QCOMPARE(proposal->title(), QString("Later"));
        QCOMPARE(written().size(), 2);
        proposal->create();
        QTRY_COMPARE(written().size(), 4);
        QTRY_COMPARE(backend->noticeMessage(), QString("Created “Later” with 1 items."));

        // The same through `chitra mcp`: the time runs out, then an answer; both in one session,
        // so the first question's late answer must not be taken for the second's.
        QProcess server;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const char *name : {"DISPLAY", "WAYLAND_DISPLAY"})
            env.remove(QLatin1String(name));
        env.insert("QT_QPA_PLATFORM", "offscreen");
        env.insert("XDG_RUNTIME_DIR", m_dataHome.path());
        server.setProcessEnvironment(env);
        server.start(QCoreApplication::applicationDirPath() + "/chitra", {"mcp"});
        const auto call = [&](const QJsonObject &arguments) {
            server.write(QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/call"},
                                                   {"params", QJsonObject{{"name", "propose_album"}, {"arguments", arguments}}}})
                             .toJson(QJsonDocument::Compact) + '\n');
        };
        const auto answer = [&] {
            const QJsonObject reply = QJsonDocument::fromJson(server.readLine()).object().value("result").toObject();
            return reply.value("isError").toBool() ? QJsonObject() : reply.value("structuredContent").toObject();
        };
        server.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-11-25\"}}\n");
        QTRY_VERIFY_WITH_TIMEOUT(server.canReadLine(), 15000);
        server.readLine();
        call({{"title", "Agent 1"}, {"ids", QJsonArray{"ok"}}, {"timeout", 1}});
        QTRY_VERIFY_WITH_TIMEOUT(server.canReadLine(), 15000);
        QCOMPARE(answer().value("outcome").toString(), QString("unanswered"));
        QTRY_VERIFY(proposal->asking());
        proposal->cancel();
        call({{"title", "Agent 2"}, {"ids", QJsonArray{"ok", "missing"}}}); // waits 240 s by default
        QTRY_VERIFY_WITH_TIMEOUT(proposal->asking(), 15000);
        QCOMPARE(proposal->title(), QString("Agent 2"));
        QTest::qWait(1200); // longer than the first one waited
        QVERIFY(!server.canReadLine());
        proposal->create();
        QTRY_VERIFY_WITH_TIMEOUT(server.canReadLine(), 15000);
        result = answer();
        QCOMPARE(result.value("outcome").toString(), QString("created"));
        QCOMPARE(result.value("added").toInt(), 1);
        QCOMPARE(result.value("skipped").toArray().size(), 1);
        QCOMPARE(written().size(), 6);
        server.closeWriteChannel();
        QTRY_VERIFY_WITH_TIMEOUT(ended(server), 15000);

        // Nothing to add, and mistakes in the arguments.
        for (const auto &[args, code] : QList<std::pair<QStringList, int>>{
                 {{"propose", "album", "Alps", "missing"}, 1},
                 {{"propose", "album", " ", "ok"}, 2},
                 {{"propose", "album", "Alps"}, 2},
                 {{"propose", "album", "Alps", "ok", "--timeout", "0"}, 2},
                 {{"propose", "favorite", "ok"}, 2},
                 {{"propose"}, 2}}) {
            process = chitraCli(args);
            QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
            QVERIFY2(process->exitCode() == code, qPrintable(args.join(' ')));
        }

        // Quitting with the question open.
        process = chitraCli({"propose", "album", "Alps", "ok", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(proposal->asking(), 15000);
        backend.reset();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 3);
        result = json(*process);
        QCOMPARE(result.value("outcome").toString(), QString("cancelled"));
        QCOMPARE(result.value("reason").toString(), QString("closed"));
        QCOMPARE(written().size(), 6);
    }

    // An app that couldn't open its catalog has nothing to propose to, but it must answer (and
    // start and quit without crashing).
    void proposeToAnAppWithoutALibraryIsAnswered() {
        QTemporaryDir dir;
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        options.dataDir = dir.filePath("data");
        options.cacheDir = dir.filePath("cache");
        options.sessionDir = dir.filePath("session");
        options.autoStartICloud = false;
        QVERIFY(QDir().mkpath(options.dataDir));
        const QString path = QDir(options.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(path); // made by a newer Chitra
            QVERIFY(db.open());
            QCOMPARE(sqlite3_exec(db.handle(), "PRAGMA user_version = 9999;", nullptr, nullptr, nullptr), SQLITE_OK);
        }
        SingleInstance running;
        QVERIFY(running.claim());
        chitra::Backend backend(options);
        backend.serve(&running);
        auto process = chitraCli({"propose", "album", "Alps", "ok", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 1);
        const QJsonObject result = QJsonDocument::fromJson(process->readAllStandardOutput()).object();
        QCOMPARE(result.value("reason").toString(), QString("no_library"));
    }

    // --timeout also covers the write after Create: what it says must be true then too.
    void proposeTimesOutWhileTheAlbumIsCreated() {
        QVERIFY(QFile::exists(sidecarPath()) || makeLibrary());
        QFile::remove(m_dataHome.filePath("album-commands"));
        QFile::remove(m_dataHome.filePath("album-release"));
        SingleInstance running;
        QVERIFY(running.claim());
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        options.sessionDir = m_dataHome.filePath("session");
        options.syncExecutable = sidecarPath();
        options.autoStartICloud = true;
        chitra::Backend backend(options);
        backend.serve(&running);
        QTRY_VERIFY_WITH_TIMEOUT(backend.canAlbums(), 15000);
        auto process = chitraCli({"propose", "album", "Slow", "ok", "--timeout", "2", "--json"});
        QTRY_VERIFY_WITH_TIMEOUT(backend.albumProposal()->asking(), 15000);
        backend.albumProposal()->create();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 4);
        const QJsonObject result = QJsonDocument::fromJson(process->readAllStandardOutput()).object();
        QCOMPARE(result.value("outcome").toString(), QString("unanswered"));
        QVERIFY2(result.value("message").toString().contains("if they pressed Create, it is being created"),
                 qPrintable(result.value("message").toString()));
        QFile release(m_dataHome.filePath("album-release"));
        QVERIFY(release.open(QIODevice::WriteOnly));
        QTRY_COMPARE_WITH_TIMEOUT(backend.noticeMessage(), QString("Created “Slow” with 1 items."), 15000);
    }

    // The first start after an update migrates the catalog: `propose` leaves that to the app it
    // starts, instead of refusing a library only this version can't read yet.
    void proposeStartsTheAppOnACatalogToMigrate() {
        QVERIFY(QFile::exists(sidecarPath()) || makeLibrary());
        QTemporaryDir home;
        QVERIFY(QDir().mkpath(home.filePath("chitra")));
        const QString path = home.filePath("chitra/catalog.db");
        QVector<chitra::MigrationStep> steps = chitra::SchemaMigrations::load(chitra::SchemaMigrations::defaultDirectory());
        const int current = steps.last().version;
        steps.removeLast();
        sqlite3 *raw = nullptr;
        QCOMPARE(sqlite3_open(path.toUtf8().constData(), &raw), SQLITE_OK);
        const auto migrated = chitra::SchemaMigrations::migrate(raw, path, steps);
        QVERIFY2(migrated.status == chitra::MigrationOutcome::Status::Migrated, qPrintable(migrated.error));
        QCOMPARE(sqlite3_exec(raw, "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos');"
                                   "INSERT INTO assets (source_id, asset_id, master_id, zone_name, capture_epoch_ms, local_day)"
                                   " VALUES ('icloud', 'old', 'old', 'PrimarySync', 1783641600000, 20260710);",
                              nullptr, nullptr, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_close(raw), SQLITE_OK);

        const QByteArray savedOffline = qgetenv("CHITRA_OFFLINE"); // bin/test and the QA runner set it
        qputenv("CHITRA_OFFLINE", "0");
        qputenv("XDG_DATA_HOME", home.path().toUtf8());
        qputenv("OMARCHY_LOOK_SCREENSHOT", home.filePath("shot.png").toUtf8()); // and it quits
        qputenv("CHITRA_SYNC_BIN", sidecarPath().toUtf8());
        auto process = chitraCli({"propose", "album", "Alps", "old", "--json"});
        const bool finished = process->waitForFinished(45000);
        qunsetenv("OMARCHY_LOOK_SCREENSHOT");
        qunsetenv("CHITRA_SYNC_BIN");
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        savedOffline.isNull() ? qunsetenv("CHITRA_OFFLINE") : qputenv("CHITRA_OFFLINE", savedOffline);
        QVERIFY(finished);
        const QByteArray output = process->readAllStandardOutput();
        QVERIFY2(process->exitCode() == 3, output); // it asked, and quit without an answer
        chitra::CatalogDb db(path);
        QString error;
        QVERIFY2(db.openReadOnly(&error), qPrintable(error)); // which refuses any schema but the current
        QVERIFY(current > steps.last().version);
    }

    // With no app running, `propose` starts one. It asks, and quits here without an answer (the
    // picture it saves of its window shows the question): nothing is written.
    void proposeStartsTheAppAndHearsItQuit() {
        QVERIFY(QFile::exists(sidecarPath()) || makeLibrary());
        QFile::remove(m_dataHome.filePath("album-commands"));
        QVERIFY(!SingleInstance::isRunning());
        const QString shot = m_dataHome.filePath("proposal.png");
        qputenv("OMARCHY_LOOK_SCREENSHOT", shot.toUtf8());
        qputenv("CHITRA_SYNC_BIN", sidecarPath().toUtf8());
        const QByteArray savedOffline = qgetenv("CHITRA_OFFLINE"); // bin/test and the QA runner set it
        qputenv("CHITRA_OFFLINE", "0");
        auto process = chitraCli({"propose", "album", "Alps", "a/b+c=%|d", "--json"});
        const bool finished = process->waitForFinished(45000);
        savedOffline.isNull() ? qunsetenv("CHITRA_OFFLINE") : qputenv("CHITRA_OFFLINE", savedOffline);
        qunsetenv("OMARCHY_LOOK_SCREENSHOT");
        qunsetenv("CHITRA_SYNC_BIN");
        QVERIFY(finished);
        const QByteArray output = process->readAllStandardOutput();
        QVERIFY2(process->exitCode() == 3, output);
        const QJsonObject result = QJsonDocument::fromJson(output).object();
        QCOMPARE(result.value("outcome").toString(), QString("cancelled"));
        QCOMPARE(result.value("reason").toString(), QString("closed"));
        QVERIFY(!QImage(shot).isNull());
        QVERIFY(!QFile::exists(m_dataHome.filePath("album-commands")));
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
    if (mode == "--claim" || mode == "--forward" || mode == "--stall") {
        QCoreApplication app(argc, argv);
        return runChild(app.arguments());
    }
    QGuiApplication app(argc, argv); // for Backend
    SingleInstanceTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "single_instance_tests.moc"
