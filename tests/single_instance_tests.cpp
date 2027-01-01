// Single instance (F0.5), proven with real processes: this test is the running
// instance and launches itself again as the "second launch". Needs a session bus,
// which CMake gives it with dbus-run-session.

#include <QColor>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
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

#include "autoindex.h"
#include "source_dir.h"
#include "backend.h"
#include "cachemanager.h"
#include "clicatalog.h"
#include "clifetch.h"
#include "fixture_assets.h"
#include "standin.h"
#include "indexafterclose.h"
#include "processfd.h"
#include "schemamigrations.h"
#include "search_worker.h"
#include "test_runner.h"
#include "singleinstance.h"
#include "syncserver.h"
#include "uploadcontroller.h"

#include <pwd.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include "albumproposal.h"

using chitra::SingleInstance;

namespace {

// Child modes: `--claim` exits 0 when it became the instance, 2 when the name was taken;
// `--forward TOKEN URI...` exits 0 when the running instance accepted the hand-over, 1 otherwise;
// `--stall` becomes the instance, says so, and does nothing until its stdin closes.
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

// The folder of a library that real processes use. Each one that is started while it exists has the writing end
// of a pipe, a detached one too: the pipe ends with the last of them. All but chitra-sync's server, which can be asked.
class LibraryHome : public QTemporaryDir {
public:
    LibraryHome() {
        if (::pipe(m_pipe) == 0)
            ::fcntl(m_pipe[0], F_SETFD, FD_CLOEXEC);
    }
    // Before the folder goes, or what still works in it would write into a folder that is being deleted.
    ~LibraryHome() {
        const QString left = stillThere();
        ::close(m_pipe[0]);
        if (QTest::currentTestFunction())
            QVERIFY2(left.isEmpty(), qPrintable(left));
    }
    QString stillThere() {
        using chitra::syncserver::Stop;
        if (m_pipe[1] >= 0)
            ::close(std::exchange(m_pipe[1], -1));
        if (!chitra::ready(m_pipe[0], 30000))
            return QStringLiteral("a process that the test started still runs");
        const Stop server = chitra::syncserver::stop(filePath("chitra"), true);
        return server == Stop::NotRunning || server == Stop::Stopped ? QString() : QStringLiteral("chitra-sync still runs");
    }

private:
    int m_pipe[2] = {-1, -1};
};

class SingleInstanceTests : public QObject {
    Q_OBJECT
    LibraryHome m_dataHome;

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
            auto a = fixtures::asset(QLatin1String(id), QStringLiteral("IMG.HEIC"), 20260710,
                                     1783641600000LL + assets.size() * 1000);
            a.originalChecksum = QStringLiteral("cs-") + QLatin1String(id);
            a.width = 400;
            a.height = 300;
            assets.push_back(a);
        }
        QImage image(400, 300, QImage::Format_RGB32);
        image.fill(QColor(20, 200, 40));
        if (!image.save(cacheDir + "/display/shown.png") || !fixtures::seedAssets(db, "icloud", assets)
            || !db.recordCacheEntry("icloud|a/b+c=%|d", chitra::CacheTier::Display, "display/shown.png", 1, 1))
            return false;
        return fakeSidecar(m_dataHome.path(), R"PY(
data = Path(os.environ['XDG_DATA_HOME'])
cache = Path(os.environ['XDG_CACHE_HOME']) / 'chitra'
def released(name):
    while not (data / name).exists():
        time.sleep(0.02)
def auth_resume(msg):
    auth()
    if (data / 'hold-albums').exists():  # as while the libraries open
        emit('capabilities', canUpload=True)
        note(data / 'albums-held', 'yes')
        released('open-albums')
    emit('capabilities', canAlbums=True, canUpload=True)
def uploads(msg):
    note(data / 'upload-commands', ' '.join([str(msg.get('album_id')), *(f['path'] for f in msg['files'])]))
    emit('upload_queued', id=msg['id'], ok=True,
         uploads=[dict(upload_id=n, path=f['path']) for n, f in enumerate(msg['files'], 1)])
def asset_link(msg):
    aid = msg['asset_id']
    note(data / 'link-commands', aid)
    link = {'huge': dict(size=6000000000, expires=1798062180), 'clip': dict(size=19), 'raw': dict(size=52428801),
            'big': dict(size=7000000000), 'mid': dict(size=2097152), 'late': dict(size=7000000000)}.get(aid)
    if aid == 'late':
        released('link-release')
    answer = dict(source_id='icloud', asset_id=aid, request_id=msg['request_id'])
    if link:
        emit('asset_link', url='https://links.example/' + aid, **link, **answer)
    elif aid != 'stuck':
        emit('asset_link', error='record gone', **answer)
def album(msg):
    cmd = msg['cmd']
    note(data / 'album-commands', ' '.join([cmd, msg.get('title') or ' '.join(msg['asset_ids'])]))
    if msg.get('title') == 'Slow':
        released('album-release')
    if cmd == 'album_create':
        emit('album_created', id=msg['id'], ok=True, album_id='ALBUM')
    else:
        emit('album_added', id=msg['id'], ok=True, added=msg['asset_ids'], failed=[])
def fetch(msg):
    if msg['tier'] != 'original':
        return
    for aid in msg['asset_ids']:
        asset = dict(source_id='icloud', asset_id=aid, tier='original')
        name = {'ok': 'ok.heic', 'clip': 'clip.mov', 'raw': 'raw.dng'}.get(aid)
        if name:
            (cache / 'originals').mkdir(parents=True, exist_ok=True)
            with open(cache / 'originals' / name, 'wb') as f:
                f.write(b'downloaded original')
                if aid == 'raw':
                    f.truncate(50 * 1024 * 1024 + 1)
            emit('asset_ready', cache_key='cs-' + aid, rel_path='originals/' + name, **asset)
        elif aid == 'bad':
            emit('asset_failed', reason='record gone', **asset)
serve(hello={'asset_links': True}, auth_resume=auth_resume, asset_link=asset_link, album_create=album,
      album_add=album, fetch_assets=fetch, upload=uploads)
)PY") == sidecarPath();
    }
    QString sidecarPath() const { return m_dataHome.filePath("fake-sync.standin"); }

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

    // The same library with more photos, and tests/fetch_sidecar.py as chitra-sync, which the app and
    // the commands share.
    bool makeFetchLibrary() {
        for (const char *file : {"journal", "hold", "auth", "images", "room", "work", "posting", "outdated", "chitra/sign-in-needed"})
            QFile::remove(m_dataHome.filePath(file));
        QDir(m_dataHome.filePath("cache/chitra/originals")).removeRecursively();
        QDir(m_dataHome.filePath("out")).removeRecursively();
        QFile::remove(m_dataHome.filePath("config/chitra/config.toml"));
        if (!makeLibrary())
            return false;
        chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
        if (!db.open() || sqlite3_exec(db.handle(), "DELETE FROM cache_entries WHERE cache_key != 'icloud|a/b+c=%|d';"
                                                      // The last sync was just now, so that no command starts one of its own.
                                                      "INSERT OR REPLACE INTO sync_zones (source_id, zone_name, last_sync_epoch_ms) "
                                                      "VALUES ('icloud', 'LastSync', unixepoch() * 1000);"
                                                      "DELETE FROM pending_deletions; DELETE FROM upload_queue; UPDATE assets SET is_hidden = 0, is_deleted = 0;",
                                         nullptr, nullptr, nullptr))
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
        return makeFetchSidecar(fetchSidecarPath());
    }

    static bool makeFetchSidecar(const QString &path) {
        QFile script(path);
        const QByteArray text = "#!/bin/sh\nCHITRA_TEST_SIDECAR=\"$0\" exec '" + QByteArray(kSyncPython) + "' '"
            + sourcePath("tests/fetch_sidecar.py").toUtf8() + "' \"$@\"\n";
        return script.open(QIODevice::WriteOnly) && script.write(text) == text.size()
            && script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }

    // For an app that uses that sidecar on the library where XDG_DATA_HOME says.
    static chitra::Backend::Options fetchingApp(const QString &sidecar) {
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        options.syncExecutable = sidecar;
        options.autoStartICloud = true;
        return options;
    }

    // The cached file, if there is one.
    static QString cached(const QString &key, chitra::CacheTier tier) {
        const chitra::Backend::Options paths = chitra::Backend::defaultOptions();
        chitra::CatalogDb db(paths.dataDir + "/catalog.db");
        return db.open() ? chitra::CacheManager::findPath(db, paths.cacheDir, key, tier) : QString();
    }

    // When it was last used, which decides what a full cache drops first.
    static qint64 lastUsed(const QString &key) {
        chitra::CatalogDb db(chitra::Backend::defaultOptions().dataDir + "/catalog.db");
        qint64 when = -1;
        if (db.open())
            sqlite3_exec(db.handle(), ("SELECT last_access_epoch_ms FROM cache_entries WHERE tier = 'display' AND cache_key = '"
                                       + key.toUtf8() + "'").constData(),
                         [](void *out, int, char **row, char **) { *static_cast<qint64 *>(out) = QByteArray(row[0]).toLongLong(); return 0; },
                         &when, nullptr);
        return when;
    }
    static constexpr qint64 kLongAgo = 100'000'000'000;

    QString fetchSidecarPath() const { return m_dataHome.filePath("fetch-sync"); }

    static std::unique_ptr<QProcess> fetchingCli(const QStringList &args, const QString &sidecar) {
        // The test runners set CHITRA_OFFLINE.
        qputenv("CHITRA_SYNC_BIN", sidecar.toUtf8());
        const QByteArray offline = qgetenv("CHITRA_OFFLINE");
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
    // What the commands (or the app) asked it to download, as "original ok".
    QStringList asked(const QString &who = "command") const {
        QStringList downloads;
        for (const QString &step : journal()) {
            if (step.startsWith(who + " fetch_assets "))
                downloads << step.section(' ', 2);
        }
        return downloads;
    }
    // Never two at once: each server ended before the next one's began.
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
        if (!process.waitForFinished(60000)) { // a whole index run takes several processes, on a busy machine too
            qWarning().noquote() << "still running:" << status(process);
            process.kill();
            return -1;
        }
        if (process.exitStatus() == QProcess::NormalExit)
            return process.exitCode();
        qWarning().noquote() << "crashed:" << status(process);
        return -2;
    }

    // #641: a library of its own whose photos have thumbnails: "p0" to "p2" as they are, "held" with text only a
    // larger image shows, which doesn't arrive while the file "hold" exists. The app is this process; what
    // goes on without it is the built `chitra`.
    struct IndexedAlone {
        LibraryHome home;
        QMap<QByteArray, QByteArray> before;
        std::unique_ptr<chitra::Backend> app;
        chitra::Backend::Options options;
        int started = 0; // runs without the app

        void set(const QByteArray &name, const QByteArray &value) {
            before.insert(name, qgetenv(name.constData()));
            qputenv(name.constData(), value);
        }
        ~IndexedAlone() {
            app.reset();
            chitra::indexafterclose::stop(options.dataDir);
            for (auto it = before.cbegin(); it != before.cend(); ++it)
                it->isNull() ? qunsetenv(it.key().constData()) : qputenv(it.key().constData(), *it);
        }
        bool write(const QString &file, const QByteArray &data) const {
            QFile f(home.filePath(file));
            return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
        }
        // Unplugged, the battery is low unless a test says otherwise.
        bool plugIn(bool on, int percent = 10) const {
            return write("power/AC/online", on ? "1" : "0") && write("power/BAT0/status", on ? "Charging" : "Discharging")
                && write("power/BAT0/capacity", QByteArray::number(percent));
        }
        bool init() {
            letNewChildrenBeStopped();
            const QString sidecar = home.filePath("fetch-sync");
            if (!makeFetchSidecar(sidecar)) // first: without the file, defaultOptions() finds the real one
                return false;
            set("XDG_DATA_HOME", home.path().toUtf8());
            set("XDG_CACHE_HOME", home.filePath("cache").toUtf8());
            set("XDG_CONFIG_HOME", home.filePath("config").toUtf8());
            set("CHITRA_INDEX_WORKER", "python3 \"" + sourcePath("tests/index_worker.py").toUtf8() + '"');
            set("CHITRA_INDEX_MODEL", "fake 1 4");
            set("CHITRA_SYNC_BIN", sidecar.toUtf8());
            set("CHITRA_OFFLINE", "0");
            set("CHITRA_POWER_SUPPLIES", home.filePath("power").toUtf8());
            options = chitra::Backend::defaultOptions();
            options.program = {QCoreApplication::applicationDirPath() + "/chitra"};
            options.startIndexAfterClose = [this] {
                ++started;
                chitra::indexafterclose::start(options.program);
            };
            const QDir root(home.path()), cache(options.cacheDir);
            if (!options.dataDir.startsWith(home.path()) || !root.mkpath("chitra") || !cache.mkpath("thumb") || !root.mkpath("power/AC")
                || !root.mkpath("power/BAT0") || !root.mkpath("config/chitra") || !write("power/AC/type", "Mains")
                || !write("power/BAT0/type", "Battery") || !plugIn(true) || options.syncExecutable != sidecar
                || !write("images", "{\"\": \"0 0 0 1\\nfineprint\"}") || !write("hold", {}))
                return false;
            QSettings(options.dataDir + "/settings.ini", QSettings::IniFormat).setValue("index/introduced", true);
            chitra::CatalogDb db(options.dataDir + "/catalog.db");
            QVector<chitra::LightAsset> assets;
            for (const char *id : {"p0", "p1", "p2", "held"}) {
                auto a = fixtures::asset(QLatin1String(id), QStringLiteral("IMG.HEIC"), 20260710,
                                         1783641600000LL + assets.size() * 1000);
                a.width = a.height = 400;
                assets.push_back(a);
            }
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}) || !fixtures::seedAssets(db, "icloud", assets)
                // So no command starts one.
                || sqlite3_exec(db.handle(), "INSERT INTO sync_zones (source_id, zone_name, last_sync_epoch_ms) "
                                             "VALUES ('icloud', 'LastSync', unixepoch() * 1000)", nullptr, nullptr, nullptr) != SQLITE_OK)
                return false;
            for (const chitra::LightAsset &a : std::as_const(assets)) {
                const QString rel = "thumb/" + a.assetId;
                if (!write("cache/chitra/" + rel, a.assetId == "held" ? "0 0 0 1\nblurry" : "1 0 0 0")
                    || !db.recordCacheEntry("icloud|" + a.assetId, chitra::CacheTier::Thumb, rel, 1, 1))
                    return false;
            }
            return true;
        }
        void open() { app = std::make_unique<chitra::Backend>(options); }
        void close() { app.reset(); }
        int journal(const char *what) const { return int(fixtures::readFile(home.filePath("journal")).count(what)); }
        // How often a run got as far as asking for the larger image.
        int asked() const { return journal("command fetch_assets display make-way held"); }
        std::optional<QJsonObject> alone() const { return chitra::indexafterclose::report(options.dataDir); }
        QJsonObject status() const {
            auto process = chitraCli({"status", "--json"});
            finish(*process);
            return output(*process);
        }
        QJsonObject index() const { return status().value("index").toObject(); }
    };

private slots:
    void initTestCase() {
        if (!QDBusConnection::sessionBus().isConnected())
            QSKIP("no session bus (run under dbus-run-session)");
        if (!qEnvironmentVariableIsSet("CHITRA_TEST_PRIVATE_BUS"))
            QSKIP("not on a private session bus (run it with ctest)");
        QVERIFY(m_dataHome.isValid());
        qputenv("CHITRA_OFFLINE", "1"); // as bin/test does: else a command here may start the real chitra-sync
        qunsetenv("CHITRA_MCP_MAX_READ_MB"); // whoever runs the suite may have one: servers here don't
        // Children inherit this: all of them name the same catalog, apart from any real one.
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
    }

    void cleanupTestCase() {
        const QString left = m_dataHome.stillThere();
        QVERIFY2(left.isEmpty(), qPrintable(left));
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
        QVERIFY(makeFetchLibrary());
        const QString to = m_dataHome.filePath("out");
        SingleInstance running;
        QVERIFY(running.claim());
        const chitra::Backend::Options options = fetchingApp(fetchSidecarPath());
        QVERIFY(options.dataDir.startsWith(m_dataHome.path()) && options.cacheDir.startsWith(m_dataHome.path()));
        chitra::Backend backend(options);
        backend.serve(&running);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);

        // One arrives, one fails, one never ends (and comes last: beside the app, exports have one worker).
        auto process = fetchingCli({"export", "bad", "ok", "slow", "--to", to, "--size", "original", "--timeout", "2",
                                    "--force", "--json"}, fetchSidecarPath());
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->exitCode(), 3);
        const QJsonObject result = output(*process);
        const QByteArray progress = process->readAllStandardError();
        QCOMPARE(result.value("exported").toArray().size(), 1);
        const QJsonObject exported = result.value("exported").toArray().at(0).toObject();
        QCOMPARE(exported.value("id").toString(), QStringLiteral("ok"));
        QCOMPARE(exported.value("size").toString(), QStringLiteral("original"));
        QCOMPARE(fixtures::readFile(exported.value("file").toString()), QByteArray("original of ok"));
        QCOMPARE(reasons(result), (QStringList{"bad: record gone", "slow: timed out waiting for the download"}));
        QVERIFY2(progress.contains("2 of 3"), progress.constData());
        // By the app's own sidecar, which hears that nobody waits for "slow" any more.
        QCOMPARE(asked(), (QStringList{"original bad", "original ok", "original slow"}));
        QVERIFY(journal().contains("command cancel_fetches original slow"));
        QCOMPARE(journal().count("start"), 1);

        // `get` through `chitra mcp` downloads the same way, and the file is read back.
        // (The export's download is removed from the cache first.)
        QVERIFY(QFile::remove(cached("cs-ok", chitra::CacheTier::Original)));
        {
            auto mcp = fetchingCli({"mcp"}, fetchSidecarPath());
            const auto send = [&](const QByteArray &request) { mcp->write(request + '\n'); };
            const auto reply = [&] {
                if (!QTest::qWaitFor([&] { return mcp->canReadLine(); }, 30000))
                    return QJsonObject();
                return QJsonDocument::fromJson(mcp->readLine()).object().value("result").toObject();
            };
            const auto ask = [&](const QByteArray &request) { send(request); return reply(); };
            QVERIFY(!ask("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                         "\"params\":{\"protocolVersion\":\"2025-11-25\"}}").isEmpty());
            // One more photo, already in the cache: the files come in the order asked for.
            chitra::CatalogDb db(options.dataDir + "/catalog.db");
            QVERIFY(db.open());
            QVERIFY(QDir().mkpath(m_dataHome.filePath("cache/chitra/originals")));
            QVERIFY(mark("cache/chitra/originals/shown.heic", "cached original"));
            QVERIFY(db.recordCacheEntry("cs-a/b+c=%|d", chitra::CacheTier::Original, "originals/shown.heic", 15, 1));
            const QJsonObject got =
                ask("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"get\","
                    "\"arguments\":{\"ids\":[\"ok\",\"a/b+c=%|d\",\"bad\"],\"size\":\"original\"}}}")
                    .value("structuredContent").toObject();
            QCOMPARE(asked().mid(3), (QStringList{"original ok", "original bad"}));
            QCOMPARE(reasons(got), QStringList{"bad: record gone"});
            const QJsonArray files = got.value("files").toArray();
            QCOMPARE(files.size(), 2);
            QCOMPARE(files.at(0).toObject().value("id").toString(), QStringLiteral("ok"));
            QCOMPARE(files.at(1).toObject().value("id").toString(), QStringLiteral("a/b+c=%|d"));
            const QString uri = files.at(0).toObject().value("uri").toString();
            const QByteArray read = QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", 3}, {"method", "resources/read"},
                                                              {"params", QJsonObject{{"uri", uri}}}})
                                        .toJson(QJsonDocument::Compact);
            const QJsonObject contents = ask(read).value("contents").toArray().at(0).toObject();
            QCOMPARE(QByteArray::fromBase64(contents.value("blob").toString().toLatin1()), QByteArray("original of ok"));

            // Hidden while `get` waits for another photo's download: nothing of it is listed.
            QVERIFY(mark("hold"));
            send("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"get\","
                 "\"arguments\":{\"ids\":[\"ok\",\"held1\"],\"size\":\"original\"}}}");
            QTRY_COMPARE_WITH_TIMEOUT(asked().size(), 6, 15000); // "ok" was in the cache
            QCOMPARE(asked().last(), QStringLiteral("original held1"));
            QCOMPARE(sqlite3_exec(db.handle(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'ok'", nullptr, nullptr, nullptr), SQLITE_OK);
            QVERIFY(QFile::remove(m_dataHome.filePath("hold")));
            const QJsonObject later = reply();
            const QJsonObject listed = later.value("structuredContent").toObject();
            QCOMPARE(listed.value("files").toArray().size(), 1);
            QCOMPARE(listed.value("files").toArray().at(0).toObject().value("id").toString(), QStringLiteral("held1"));
            QCOMPARE(listed.value("not_found").toArray(), QJsonArray{"ok"});
            QCOMPARE(later.value("content").toArray().size(), 2); // the list, and the link to the other one
            QCOMPARE(sqlite3_exec(db.handle(), "UPDATE assets SET is_hidden = 0 WHERE asset_id = 'ok'", nullptr, nullptr, nullptr), SQLITE_OK);
            mcp->closeWriteChannel();
            QTRY_VERIFY_WITH_TIMEOUT(ended(*mcp), 15000);
        }

        // Signed out while a download is awaited: it ends, with the reason.
        process = fetchingCli({"export", "slow", "--to", to, "--size", "original", "--json"}, fetchSidecarPath());
        QTRY_COMPARE_WITH_TIMEOUT(asked().size(), 7, 15000);
        QVERIFY(mark("auth", "needs_login"));
        backend.signOut();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 3);
        QCOMPARE(reasons(output(*process)), QStringList{"slow: offline or signed out of iCloud: open Chitra on the computer "
                                                        "that has this library"});

        // And while signed out, nothing can arrive: said at once, not after the timeout.
        process = fetchingCli({"export", "slow", "--to", to, "--size", "original", "--json"}, fetchSidecarPath());
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(reasons(output(*process)), QStringList{"slow: not signed in to iCloud: open Chitra on the computer that has "
                                                        "this library and sign in"});
        QCOMPARE(asked().size(), 7);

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

    // Whatever a caller asks for: hidden, deleted and unknown photos get neither a download nor a link.
    void nothingIsFetchedOfPhotosThatMayNotLeave() {
        QVERIFY(makeFetchLibrary());
        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open());
            QCOMPARE(sqlite3_exec(db.handle(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'next1';"
                                               "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'next2';"
                                               "INSERT INTO pending_deletions (source_id, asset_id, held) VALUES ('icloud', 'held1', 1);",
                                  nullptr, nullptr, nullptr), SQLITE_OK);
        }
        cli::Fetcher fetcher(fetchingApp(fetchSidecarPath()));
        const auto file = [](const char *id, const char *source = "icloud") {
            chitra::query::CachedFile photo;
            photo.id = id;
            photo.source = source;
            return photo;
        };
        QStringList answers;
        const auto ended = [&](const chitra::query::CachedFile &photo, const QString &error) {
            answers << photo.id + ": " + error;
            return true;
        };
        QCOMPARE(cli::downloadFiles(fetcher, {file("next1"), file("next2"), file("held1"), file("nope"), file("ok")},
                                    chitra::CacheTier::Original, 15, ended), cli::Downloads::Ended);
        const QString no = "no such photo";
        QCOMPARE(answers, (QStringList{"next1: " + no, "next2: " + no, "held1: " + no, "nope: " + no, "ok: "}));
        bool answered = false;
        for (const char *id : {"next1", "next2", "held1", "nope"}) {
            QCOMPARE(fetcher.link(file(id), 15, &answered), (QJsonObject{{"error", no}}));
            QVERIFY(answered);
        }
        QCOMPARE(fetcher.link(file("huge"), 15, &answered),
                 (QJsonObject{{"url", "https://links.example/huge"}, {"size", 6000000000LL}, {"expires", 1798062180}}));
        QCOMPARE(fetcher.link(file("bad"), 15, &answered), (QJsonObject{{"error", "record gone"}}));
        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            QCOMPARE(sqlite3_exec(db.handle(), "INSERT INTO assets (source_id, asset_id, zone_name) VALUES "
                                               "('icloud_shared', 's1', 'SharedStream');", nullptr, nullptr, nullptr), SQLITE_OK);
        }
        QCOMPARE(fetcher.link(file("s1", "icloud_shared"), 15, &answered),
                 (QJsonObject{{"error", "not something Chitra can make a link for"}}));
        QCOMPARE(asked(), QStringList{"original ok"});
        QCOMPARE(journal().filter("command asset_link"), (QStringList{"command asset_link huge", "command asset_link bad"}));
    }

    // As many photos as one iCloud lookup covers wait beside the four that chitra-sync downloads at once (#826),
    // and no more: one hidden meanwhile is never asked for. A stop takes all of them back.
    void aCommandAsksForAFewDownloadsAhead() {
        QVERIFY(makeFetchLibrary());
        QVector<chitra::query::CachedFile> wanted;
        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open());
            for (int n = 0; n < 40; ++n) {
                chitra::query::CachedFile photo;
                photo.id = QStringLiteral("held-%1").arg(n);
                photo.source = "icloud";
                wanted << photo;
                QCOMPARE(sqlite3_exec(db.handle(), QStringLiteral("INSERT OR IGNORE INTO assets (source_id, asset_id, zone_name) "
                                                                  "VALUES ('icloud', '%1', 'PrimarySync');").arg(photo.id).toUtf8().constData(),
                                      nullptr, nullptr, nullptr), SQLITE_OK);
            }
        }
        QVERIFY(QFile(m_dataHome.filePath("hold")).open(QIODevice::WriteOnly));
        int stop[2];
        QCOMPARE(::pipe(stop), 0);
        const auto closeBoth = qScopeGuard([&stop] { ::close(stop[0]); ::close(stop[1]); });
        QTimer look;
        connect(&look, &QTimer::timeout, this, [&] {
            if (asked().size() >= 28 && ::write(stop[1], "x", 1) == 1)
                look.stop();
        });
        look.start(20);
        cli::Fetcher fetcher(fetchingApp(fetchSidecarPath()));
        const auto ended = [](const chitra::query::CachedFile &, const QString &) { return true; };
        QCOMPARE(cli::downloadFiles(fetcher, wanted, chitra::CacheTier::Display, 30, ended, stop[0]), cli::Downloads::Stopped);
        QTRY_COMPARE_WITH_TIMEOUT(journal().filter("command cancel_fetches display held-").size(), 28, 15000);
        QCOMPARE(asked().size(), 28);
    }

    // Files too large for one MCP message (#490): `get` gives iCloud's own link to them.
    void largeOriginalsComeAsLinks() {
        QVERIFY(makeFetchLibrary());
        const chitra::Backend::Options options = fetchingApp(fetchSidecarPath());
        QVERIFY(options.dataDir.startsWith(m_dataHome.path()) && options.cacheDir.startsWith(m_dataHome.path()));
        {
            // Videos, except "raw". ("huge" is one already.)
            chitra::CatalogDb db(options.dataDir + "/catalog.db");
            QVERIFY(db.open());
            const auto add = [&](const char *id, const char *name, int kinds) {
                const QByteArray sql = QStringLiteral(
                    "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum) "
                    "VALUES ('icloud', '%1', '%2', 'video', 4, 3, 'cs-%1');"
                    "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
                    "media_kinds) VALUES ('icloud', '%1', 'PrimarySync', '%1', 1783641600000, 20260710, %3);")
                    .arg(id, name).arg(kinds).toUtf8();
                return sqlite3_exec(db.handle(), sql.constData(), nullptr, nullptr, nullptr) == SQLITE_OK;
            };
            QVERIFY(add("clip", "IMG_3.MOV", chitra::MediaVideo) && add("raw", "IMG_5.DNG", 0)
                    && add("held-link", "IMG_8.MOV", chitra::MediaVideo) && add("mid", "IMG_10.MOV", chitra::MediaVideo));
            QCOMPARE(sqlite3_exec(db.handle(), "UPDATE assets SET media_kinds = 1 WHERE asset_id = 'slow'", nullptr, nullptr, nullptr), SQLITE_OK);
        }
        static_assert(chitra::MediaVideo == 1);
        SingleInstance running;
        QVERIFY(running.claim());
        chitra::Backend backend(options);
        backend.serve(&running);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);
        // The photos the sidecar was asked for a link to.
        const auto linked = [&] {
            QStringList ids;
            for (const QString &step : journal().filter("command asset_link "))
                ids << step.section(' ', 2);
            return ids;
        };

        auto mcp = fetchingCli({"mcp"}, fetchSidecarPath());
        int id = 0;
        const auto send = [&](const QString &method, const QJsonObject &params) {
            mcp->write(QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", ++id}, {"method", method}, {"params", params}})
                           .toJson(QJsonDocument::Compact) + '\n');
        };
        const auto reply = [&] {
            if (!QTest::qWaitFor([&] { return mcp->canReadLine(); }, 30000))
                return QJsonObject();
            return QJsonDocument::fromJson(mcp->readLine()).object().value("result").toObject();
        };
        const auto sendGet = [&](const QJsonArray &ids) {
            send("tools/call", {{"name", "get"}, {"arguments", QJsonObject{{"ids", ids}, {"size", "original"}}}});
        };
        const auto get = [&](const QJsonArray &ids) { sendGet(ids); return reply(); };
        send("initialize", {{"protocolVersion", "2025-11-25"}});
        QVERIFY(!reply().isEmpty());

        // A large video: the link, and no download.
        const QJsonObject huge{{"id", "huge"}, {"size", "original"}, {"bytes", 6000000000LL},
                               {"name", "20260710-000000_huge.MOV"}, {"url", "https://links.example/huge"},
                               {"expires", "2026-12-23T21:43:00Z"}};
        QJsonObject result = get({"huge"});
        QJsonObject answer = result.value("structuredContent").toObject();
        QCOMPARE(answer.take("catalog").toObject().value("sync").toString(), "current");
        QCOMPARE(answer,
                 (QJsonObject{{"files", QJsonArray()}, {"missing", QJsonArray()}, {"not_found", QJsonArray()},
                              {"too_large", QJsonArray{huge}}}));
        QCOMPARE(result.value("content").toArray().size(), 1); // no resource_link
        QCOMPARE(asked(), QStringList());

        // A video that fits is downloaded and returned; a photo is found too large only then.
        result = get({"huge", "clip", "raw"}).value("structuredContent").toObject();
        QCOMPARE(result.value("missing").toArray(), QJsonArray());
        QCOMPARE(result.value("files").toArray().size(), 1);
        const QJsonObject clip = result.value("files").toArray().at(0).toObject();
        QCOMPARE(clip.value("id").toString(), QStringLiteral("clip"));
        QCOMPARE(clip.value("bytes").toInt(), 16);
        QVERIFY(!clip.contains("url"));
        QCOMPARE(fixtures::readFile(cached("cs-clip", chitra::CacheTier::Original)), QByteArray("original of clip"));
        QCOMPARE(result.value("too_large").toArray(),
                 (QJsonArray{huge, QJsonObject{{"id", "raw"}, {"size", "original"}, {"bytes", 52428801},
                                               {"name", "20260710-000000_IMG_5.DNG"},
                                               {"url", "https://links.example/raw"}}}));
        QCOMPARE(asked(), (QStringList{"original clip", "original raw"}));
        // "huge" was asked for again once the others were downloaded: its link is minutes old by then.
        QCOMPARE(linked(), (QStringList{"huge", "huge", "clip", "huge", "raw"}));

        // Hidden while `get` asks for the next video's link: its own link, already in hand, is not sent.
        chitra::CatalogDb db(options.dataDir + "/catalog.db");
        QVERIFY(db.open());
        const auto hidden = [&db](const char *id, int value) {
            const QByteArray sql = QStringLiteral("UPDATE assets SET is_hidden = %1 WHERE asset_id = '%2'")
                                       .arg(value).arg(QLatin1String(id)).toUtf8();
            return sqlite3_exec(db.handle(), sql.constData(), nullptr, nullptr, nullptr) == SQLITE_OK;
        };
        QVERIFY(mark("hold"));
        sendGet({"huge", "held-link"});
        QTRY_COMPARE_WITH_TIMEOUT(linked().last(), QStringLiteral("held-link"), 15000);
        QVERIFY(hidden("huge", 1));
        QVERIFY(QFile::remove(m_dataHome.filePath("hold")));
        result = reply().value("structuredContent").toObject();
        QCOMPARE(result.value("not_found").toArray(), QJsonArray{"huge"});
        QCOMPARE(result.value("too_large").toArray().size(), 1);
        QCOMPARE(result.value("too_large").toArray().at(0).toObject().value("id").toString(), QStringLiteral("held-link"));
        QVERIFY(hidden("huge", 0));

        // Hidden while iCloud is asked for its own link: that isn't sent either.
        QVERIFY(mark("hold"));
        const qsizetype before = linked().size();
        sendGet({"held-link"});
        QTRY_COMPARE_WITH_TIMEOUT(linked().size(), before + 1, 15000);
        QVERIFY(hidden("held-link", 1));
        QVERIFY(QFile::remove(m_dataHome.filePath("hold")));
        const QJsonObject late = reply();
        QCOMPARE(late.value("structuredContent").toObject().value("not_found").toArray(), QJsonArray{"held-link"});
        QVERIFY(!QJsonDocument(late).toJson().contains("links.example"));

        // Signed out while a link is awaited.
        sendGet({"slow", "huge"});
        QTRY_COMPARE_WITH_TIMEOUT(linked().last(), QStringLiteral("slow"), 15000);
        QVERIFY(mark("auth", "needs_login"));
        backend.signOut();
        QCOMPARE(reasons(reply().value("structuredContent").toObject()),
                 (QStringList{"slow: offline or signed out of iCloud: open Chitra on the computer that has this library",
                              "huge: offline or signed out of iCloud: open Chitra on the computer that has this library"}));
        QCOMPARE(linked().last(), QStringLiteral("slow")); // the next one isn't asked for
        QVERIFY(QFile::remove(m_dataHome.filePath("auth")));
        mcp->closeWriteChannel();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*mcp), 15000);

        // A lower limit (#504): a video under 50 MiB but over it comes as a link, not downloaded.
        {
            auto low = fetchingCli({"mcp", "--max-read-mb", "1"}, fetchSidecarPath());
            const auto askLow = [&](const QByteArray &request) {
                low->write(request + '\n');
                if (!QTest::qWaitFor([&] { return low->canReadLine(); }, 30000))
                    return QJsonObject();
                return QJsonDocument::fromJson(low->readLine()).object().value("result").toObject();
            };
            QVERIFY(!askLow("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                            "\"params\":{\"protocolVersion\":\"2025-11-25\"}}").isEmpty());
            const QStringList downloadsBefore = asked();
            const QJsonObject mid =
                askLow("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"get\","
                       "\"arguments\":{\"ids\":[\"mid\"],\"size\":\"original\"}}}");
            QCOMPARE(mid.value("structuredContent").toObject().value("too_large").toArray(),
                     (QJsonArray{QJsonObject{{"id", "mid"}, {"size", "original"}, {"bytes", 2097152},
                                             {"name", "20260710-000000_IMG_10.MOV"},
                                             {"url", "https://links.example/mid"}}}));
            QCOMPARE(mid.value("content").toArray().size(), 1); // no resource_link
            QCOMPARE(asked(), downloadsBefore);
            low->closeWriteChannel();
            QTRY_VERIFY_WITH_TIMEOUT(ended(*low), 15000);
        }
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
        QCOMPARE(did.mid(0, 4), (QStringList{"start", "arrive guest", "command hello", "command auth_resume"}));
        QCOMPARE(did.filter("command ").size(), 5);
        QCOMPARE(asked(), (QStringList{"original ok", "original bad", "original next1"}));
        QCOMPARE(did.last(), QStringLiteral("stop"));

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
        QCOMPARE(asked(), QStringList{"original next2"}); // not the large one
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

    // One sidecar for all: the app starts while a command downloads, and wants the same photo.
    void theAppAndACommandDownloadAPhotoOnce() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(mark("hold"));
        auto first = fetchingCli({"export", "held1", "--to", m_dataHome.filePath("out"), "--size", "medium", "--json"}, fetchSidecarPath());
        QTRY_COMPARE_WITH_TIMEOUT(asked(), QStringList{"display held1"}, 15000);

        SingleInstance running;
        QVERIFY(running.claim());
        chitra::Backend backend(fetchingApp(fetchSidecarPath()));
        backend.serve(&running);
        // It doesn't wait for the command to end.
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);
        backend.openViewerForKeys({"icloud|held1"});
        QVERIFY(backend.viewerOpen());
        QTRY_VERIFY_WITH_TIMEOUT(asked("app").contains("display held1"), 15000);
        // A second command joins them.
        auto second = fetchingCli({"export", "ok", "--to", m_dataHome.filePath("out2"), "--size", "thumb", "--json"}, fetchSidecarPath());
        QTRY_VERIFY_WITH_TIMEOUT(ended(*second), 15000);
        QCOMPARE(exportedIds(output(*second)), QStringList{"ok"});
        QCOMPARE(first->state(), QProcess::Running);

        QVERIFY(QFile::remove(m_dataHome.filePath("hold")));
        QTRY_VERIFY_WITH_TIMEOUT(ended(*first), 15000);
        QCOMPARE(exportedIds(output(*first)), QStringList{"held1"});
        QCOMPARE(journal().filter("downloaded display held1").size(), 1);
        QCOMPARE(journal().filter(QRegularExpression("^start$")).size(), 1);
    }

    void twoCommandsShareTheSidecar() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(mark("hold"));
        auto first = exportOriginals({"held1"});
        QTRY_COMPARE_WITH_TIMEOUT(asked().size(), 1, 15000);
        auto second = exportOriginals({"ok"}, "out2");
        QCOMPARE(finish(*second), 0); // the first is still at it
        QCOMPARE(exportedIds(output(*second)), QStringList{"ok"});
        QVERIFY(QFile::remove(m_dataHome.filePath("hold")));
        QCOMPARE(finish(*first), 0);
        QVERIFY(oneAtATime(1));
        QVERIFY(sidecarsGone());
    }

    // A command that is killed takes its sidecar with it, and one that gives up stops it.
    void nothingIsLeftOfACommandThatIsCutShort() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(mark("hold"));
        auto process = exportOriginals({"held1"});
        QTRY_COMPARE_WITH_TIMEOUT(asked().size(), 1, 15000);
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
            "ok: the library's folder can't be shared between Chitra's programs, because its file system has no "
            "file locks or no sockets: Chitra can't sync or download there"});
        QVERIFY(sidecarsGone());
    }

    // An app that hangs, or one that can't be seen, keeps no command from downloading.
    void aStalledAppHoldsNothingUp() {
        QVERIFY(makeFetchLibrary());
        QProcess app;
        app.start(QCoreApplication::applicationFilePath(), {"--stall"});
        QVERIFY2(app.waitForReadyRead(15000), qPrintable(status(app)));
        QCOMPARE(app.readAllStandardOutput(), QByteArray("claimed\n"));
        auto process = exportOriginals({"ok"});
        QCOMPARE(finish(*process), 0);
        QCOMPARE(exportedIds(output(*process)), QStringList{"ok"});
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

    // The user's cache limit holds for what a command downloads, too. The app sees to it if there is
    // one, else the command, also when it has no session bus and can't tell.
    void aCommandsDownloadsKeepTheCacheLimit_data() {
        QTest::addColumn<bool>("appRuns");
        QTest::addColumn<bool>("bus");
        QTest::newRow("no app") << false << true;
        QTest::newRow("the app runs") << true << true;
        QTest::newRow("the app runs, no session bus") << true << false;
    }
    void aCommandsDownloadsKeepTheCacheLimit() {
        QFETCH(bool, appRuns);
        QFETCH(bool, bus);
        QVERIFY(makeFetchLibrary());
        QVERIFY(QDir().mkpath(m_dataHome.filePath("config/chitra")));
        QVERIFY(mark("config/chitra/config.toml", "[cache]\nlimit_gb = 0.00001\nprepare_previews = false\n")); // 10.7 kB
        const auto removeConfig = qScopeGuard([&] { QFile::remove(m_dataHome.filePath("config/chitra/config.toml")); });
        SingleInstance running;
        std::unique_ptr<chitra::Backend> backend;
        if (appRuns) {
            QVERIFY(running.claim());
            backend = std::make_unique<chitra::Backend>(fetchingApp(fetchSidecarPath()));
            backend->serve(&running);
            QTRY_COMPARE_WITH_TIMEOUT(backend->authState(), QStringLiteral("authenticated"), 15000);
        }
        const QString old = m_dataHome.filePath("cache/chitra/originals/old.heic");
        QVERIFY(QDir().mkpath(QFileInfo(old).path()));
        QVERIFY(mark("cache/chitra/originals/old.heic", QByteArray(20000, 'x')));
        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.recordCacheEntry("cs-next1", chitra::CacheTier::Original, "originals/old.heic", 20000, 1));
        }
        const QByteArray address = qgetenv("DBUS_SESSION_BUS_ADDRESS"), runtime = qgetenv("XDG_RUNTIME_DIR");
        if (!bus) {
            QVERIFY(QDir().mkpath(m_dataHome.filePath("no-bus")));
            qunsetenv("DBUS_SESSION_BUS_ADDRESS");
            qputenv("XDG_RUNTIME_DIR", m_dataHome.filePath("no-bus").toUtf8());
        }
        auto process = exportOriginals({"ok"});
        qputenv("DBUS_SESSION_BUS_ADDRESS", address);
        runtime.isNull() ? qunsetenv("XDG_RUNTIME_DIR") : qputenv("XDG_RUNTIME_DIR", runtime);
        QCOMPARE(finish(*process), 0); // this process, the app, does nothing meanwhile
        QCOMPARE(exportedIds(output(*process)), QStringList{"ok"});
        QCOMPARE(QFile::exists(old), appRuns && bus);
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(old), 15000);
        QVERIFY(!cached("cs-ok", chitra::CacheTier::Original).isEmpty());
    }

    // `chitra index --fetch`, alone and beside the app (this process), with a cache that only ever
    // holds the 50 newest medium sizes. The worker's models are stand-ins.
    void indexFetchesLargerImagesAndReadsThem_data() {
        QTest::addColumn<bool>("appRuns");
        QTest::newRow("no app") << false;
        QTest::newRow("the app runs") << true;
    }
    void indexFetchesLargerImagesAndReadsThem() {
        QFETCH(bool, appRuns);
        LibraryHome home;
        QVERIFY(home.isValid());
        const auto restore = qScopeGuard([names = QList<QByteArray>{"XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME"},
                                          values = QList<QByteArray>{qgetenv("XDG_DATA_HOME"), qgetenv("XDG_CACHE_HOME"),
                                                                     qgetenv("XDG_CONFIG_HOME")}] {
            for (qsizetype i = 0; i < names.size(); ++i)
                values.at(i).isNull() ? qunsetenv(names.at(i)) : qputenv(names.at(i), values.at(i));
            qunsetenv("CHITRA_INDEX_WORKER");
            qunsetenv("ASKED");
        });
        qputenv("XDG_DATA_HOME", home.path().toUtf8());
        qputenv("XDG_CACHE_HOME", home.filePath("cache").toUtf8());
        qputenv("XDG_CONFIG_HOME", home.filePath("config").toUtf8());
        qputenv("CHITRA_INDEX_WORKER", "python3 \"" + sourcePath("tests/index_worker.py").toUtf8() + '"');
        qputenv("ASKED", home.filePath("asked").toUtf8());
        const QString cacheDir = home.filePath("cache/chitra");
        QVERIFY(QDir().mkpath(home.filePath("chitra")) && QDir().mkpath(cacheDir + "/thumb") && QDir().mkpath(cacheDir + "/display"));

        // 60 photos of documents with only a thumbnail cached, p59 the newest. "bad" is newer still, and "slow" comes after p59.
        QStringList ids;
        for (int i = 0; i < 60; ++i)
            ids << QStringLiteral("p%1").arg(i, 2, 10, QLatin1Char('0'));
        ids.insert(59, QStringLiteral("slow"));
        ids << QStringLiteral("bad");
        const auto writeFile = [](const QString &path, const QByteArray &data) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
        };
        {
            chitra::CatalogDb db(home.filePath("chitra/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (const QString &id : std::as_const(ids)) {
                auto a = fixtures::asset(id, QStringLiteral("IMG.HEIC"), 20260710,
                                         1783641600000LL + assets.size() * 1000);
                a.width = a.height = 400;
                assets.push_back(a);
                QVERIFY(writeFile(cacheDir + "/thumb/" + id, "0 0 0 1\nblurry"));
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            for (const QString &id : std::as_const(ids))
                QVERIFY(db.recordCacheEntry("icloud|" + id, chitra::CacheTier::Thumb, "thumb/" + id, 1, 1));
        }
        const QString sidecar = home.filePath("fetch-sync");
        QVERIFY(makeFetchSidecar(sidecar));
        QVERIFY(writeFile(home.filePath("room"), "50") && writeFile(home.filePath("images"), "{\"\": \"0 0 0 1\\nfineprint\"}"));
        const auto journal = [&] { return QString::fromUtf8(fixtures::readFile(home.filePath("journal"))).split('\n'); };
        const auto asked = [&] {
            QStringList downloads;
            for (const QString &line : journal().filter(" command fetch_assets "))
                downloads << line.section(' ', 3);
            return downloads;
        };

        const auto lastLine = [](QProcess &process) {
            return QJsonDocument::fromJson(process.readAllStandardOutput().trimmed().split('\n').last()).object();
        };
        const auto readFrom = [&](const QString &id) {
            auto process = chitraCli({"info", id, "--ocr", "--json"});
            process->waitForFinished(15000);
            return lastLine(*process).value("assets").toArray().at(0)["ocr_read_from"].toString();
        };

        SingleInstance running;
        std::unique_ptr<chitra::Backend> backend;
        if (appRuns) {
            QVERIFY(running.claim());
            const chitra::Backend::Options options = fetchingApp(sidecar);
            QVERIFY(options.dataDir.startsWith(home.path()) && options.cacheDir.startsWith(home.path()));
            backend = std::make_unique<chitra::Backend>(options);
            backend->serve(&running);
            QTRY_COMPARE_WITH_TIMEOUT(backend->authState(), QStringLiteral("authenticated"), 15000);
        }

        // Without the flag nothing is asked for; the summary says what it would do.
        auto process = fetchingCli({"index"}, sidecar);
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        const QByteArray summary = process->readAllStandardOutput();
        QVERIFY2(summary.contains("62 could be read better") && summary.contains("--fetch"), summary.constData());
        QCOMPARE(asked(), QStringList());

        // Stopped while "slow" is awaited: what arrived is kept, and the sidecar hears of it.
        process = fetchingCli({"index", "--fetch", "--fetch-limit", "3", "--json"}, sidecar);
        QTRY_COMPARE_WITH_TIMEOUT(asked(), (QStringList{"display bad", "display p59", "display slow"}), 30000);
        QTRY_VERIFY_WITH_TIMEOUT(!cached("icloud|p59", chitra::CacheTier::Display).isEmpty(), 15000);
        process->terminate();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 130);
        QCOMPARE(lastLine(*process).value("error")["code"].toString(), QStringLiteral("cancelled"));
        QTRY_VERIFY_WITH_TIMEOUT(!journal().filter(appRuns ? "cancel_fetches display slow" : " stop").isEmpty(), 15000);

        // The newest first, no more than the limit, and a failure is counted, not fatal.
        chitra::CatalogDb db(home.filePath("chitra/catalog.db"));
        QVERIFY(db.open());
        QCOMPARE(sqlite3_exec(db.handle(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'slow'", nullptr, nullptr, nullptr), SQLITE_OK);
        QVERIFY(QFile::remove(home.filePath("journal")));
        process = fetchingCli({"index", "--fetch", "--fetch-limit", "3", "--json"}, sidecar);
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->exitCode(), 0);
        QCOMPARE(asked(), (QStringList{"display bad", "display p58", "display p57"})); // the build itself read p59
        QJsonObject result = lastLine(*process);
        QCOMPARE(result.value("outcome").toString(), QStringLiteral("done"));
        QCOMPARE(result.value("fetched").toInt(), 2);
        QCOMPARE(result.value("read").toInt(), 2);
        QCOMPARE(result.value("failed").toInt(), 1);
        QCOMPARE(result.value("failures").toArray().at(0)["reason"].toString(), QStringLiteral("record gone"));
        QCOMPARE(result.value("remaining").toInt(), 58);
        QCOMPARE(readFrom("p57"), QStringLiteral("medium"));
        QCOMPARE(readFrom("p56"), QStringLiteral("thumb"));

        // More than the cache can hold: each batch is read before the next replaces it.
        QVERIFY(QFile::remove(home.filePath("asked")));
        process = fetchingCli({"index", "--fetch", "--json", "--gentle", "--cpu"}, sidecar);
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 60000);
        QCOMPARE(process->exitCode(), 0);
        const QStringList builds = QString::fromUtf8(fixtures::readFile(home.filePath("asked"))).split('\n').filter(QRegularExpression("^build "));
        QVERIFY(builds.filter("--photo=").size() > 1);
        for (const QString &build : builds)
            QVERIFY2(build.contains("--gentle") && build.contains("--cpu"), qPrintable(build)); // each batch, too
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
        QVERIFY(writeFile(home.filePath("auth"), "needs_login"));
        if (appRuns)
            backend->signOut();
        QVERIFY(QFile::remove(home.filePath("journal")));
        process = fetchingCli({"index", "--fetch"}, sidecar);
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->exitCode(), 0);
        const QByteArray text = process->readAllStandardOutput();
        QCOMPARE(text.count("Larger images can't be downloaded: not signed in to iCloud: open Chitra"), 1);
        QCOMPARE(asked(), QStringList());

        // A folder that can't be shared is no outage, and opening the app wouldn't help. (No app
        // runs a server there either.)
        if (appRuns)
            return;
        QVERIFY(writeFile(home.filePath("auth"), "not_lockable"));
        process = fetchingCli({"index", "--fetch", "--json"}, sidecar);
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->exitCode(), 0);
        result = lastLine(*process);
        QCOMPARE(result.value("outcome").toString(), QStringLiteral("not_shareable"));
        QVERIFY(result.value("reason").toString().startsWith("the library's folder can't be shared between Chitra's programs"));
        process = fetchingCli({"index", "--fetch"}, sidecar);
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->readAllStandardOutput().count("Larger images can't be downloaded: the library's folder can't be shared"), 1);
        QCOMPARE(asked(), QStringList());
    }

    // Photos the app has only a preview of: too small to read, or to find faces in.
    void indexFetchesLargerImagesOfPhotosWithOnlyAPreview() {
        LibraryHome home;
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
        qputenv("CHITRA_INDEX_WORKER", "python3 \"" + sourcePath("tests/index_worker.py").toUtf8() + '"');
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
                auto a = fixtures::asset(id, QStringLiteral("IMG.HEIC"), 20260710,
                                         1783641600000LL + assets.size() * 1000);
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
        const QString sidecar = home.filePath("fetch-sync");
        QVERIFY(makeFetchSidecar(sidecar));
        QVERIFY(writeFile(home.filePath("images"), "{\"face\": \"0 1 0 0\\nface 1 0 0 0\", \"\": \"0 0 0 1\\nfineprint\"}"));

        SingleInstance running;
        QVERIFY(running.claim());
        const chitra::Backend::Options options = fetchingApp(sidecar);
        QVERIFY(options.dataDir.startsWith(home.path()) && options.cacheDir.startsWith(home.path()));
        chitra::Backend backend(options);
        backend.serve(&running);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);

        QByteArray output;
        const auto index = [&](const QStringList &flags) {
            QFile::remove(home.filePath("journal"));
            auto process = fetchingCli(QStringList{"index"} + flags, sidecar);
            const bool done = QTest::qWaitFor([&] { return ended(*process); }, 30000);
            output = process->readAllStandardOutput();
            return done && process->exitCode() == 0;
        };
        const auto asked = [&] {
            QStringList all;
            const QStringList lines = QString::fromUtf8(fixtures::readFile(home.filePath("journal"))).split('\n');
            for (const QString &line : lines.filter(" command fetch_assets "))
                all << line.section(' ', 3);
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
        QVERIFY2(output.contains("7 have no thumbnail on this computer for faces or sharper search: `chitra index --fetch-thumbnails`"), output.constData());
        QVERIFY2(output.contains("1 have no thumbnail or preview") && !output.contains("are left"), output.constData());

        // Those that can't be read at all come before "read", which is newer.
        QVERIFY(index({"--fetch", "--fetch-limit", "2", "--json"}));
        QCOMPARE(asked(), (QStringList{"display text1", "display text0"}));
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
        QCOMPARE(asked(), (QStringList{"display make-way read", "thumb empty", "thumb face2", "thumb face1"}));
        QVERIFY(lastUsed("icloud|read") > 0 && lastUsed("icloud|read") < kLongAgo);
        QVERIFY(lastUsed("icloud|text1") > kLongAgo); // what the user has fetched themselves is like any other
        QCOMPARE(fetchDone().size(), 2);
        QCOMPARE(fetchDone().first()["remaining"].toInt(), 0);
        result = fetchDone().last();
        QCOMPARE(result["size"].toString(), QStringLiteral("thumb"));
        QCOMPARE(result["requested"].toInt(), 3);
        QCOMPARE(result["fetched"].toInt(), 2);
        QCOMPARE(result["faces_read"].toInt(), 2);
        QCOMPARE(result["faces_found"].toInt(), 2);
        QCOMPARE(result["failures"].toArray(), (QJsonArray{QJsonObject{{"id", "empty"}, {"reason", "Download returned no data"}}}));
        QCOMPARE(result["remaining"].toInt(), 5); // "nothing" (#650) plus text1/text0, still embedded from previews (#644)

        QVERIFY(index({"--fetch-thumbnails"}));
        QCOMPARE(asked(), (QStringList{"thumb empty", "thumb face0", "thumb nothing", "thumb text1", "thumb text0"}));
        QVERIFY2(output.contains("Downloaded thumbnails of 4 photos, read the text in 1 and found 1 faces in 2"), output.constData());
        // Then that in "face0", which doesn't look like it holds any (#993): the downloads didn't wait for it.
        QVERIFY2(output.contains("\nRead the text in 1 photos"), output.constData());
        search = chitraCli({"index", "status", "--json"});
        QVERIFY(search->waitForFinished(15000));
        QCOMPARE(QJsonDocument::fromJson(search->readAllStandardOutput()).object()["text"][QStringLiteral("others")].toInt(-1), 0);
        QVERIFY2(output.contains("1 could not be downloaded (the first: Download returned no data)"), output.constData());
        // What they show was looked at again too, in the same runs: the cache may drop a thumbnail before the next one.
        QByteArray vectors;
        sqlite3 *indexDb = nullptr;
        const auto closeIndex = qScopeGuard([&] { sqlite3_close(indexDb); });
        QCOMPARE(sqlite3_open_v2(home.filePath("chitra/index.db").toUtf8().constData(), &indexDb, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_exec(indexDb, "SELECT asset_id || ' ' || rendition || ' ' || hex(vector) FROM embeddings "
                                       "WHERE asset_id LIKE 'face%' OR asset_id IN ('empty', 'nothing') ORDER BY asset_id",
                              [](void *out, int, char **row, char **) { *static_cast<QByteArray *>(out) += QByteArray(row[0]) + '\n'; return 0; },
                              &vectors, nullptr), SQLITE_OK);
        QCOMPARE(vectors, QByteArray("empty preview 003C000000000000\nface0 thumb 0000003C00000000\n" // half floats
                                     "face1 thumb 0000003C00000000\nface2 thumb 0000003C00000000\n"
                                     "nothing thumb 000000000000003C\n")); // indexed from the thumbnail fetched for it

        // Signed out: said once for both.
        chitra::CatalogDb db(home.filePath("chitra/catalog.db"));
        QVERIFY(db.open());
        QCOMPARE(sqlite3_exec(db.handle(), "DELETE FROM cache_entries WHERE tier = 'display'", nullptr, nullptr, nullptr), SQLITE_OK);
        QVERIFY(QFile::remove(home.filePath("chitra/index.db")));
        QVERIFY(writeFile(home.filePath("auth"), "needs_login"));
        backend.signOut();
        QVERIFY(index({"--fetch", "--fetch-thumbnails"}));
        QCOMPARE(output.count("can't be downloaded: not signed in"), 1);
        QCOMPARE(asked(), QStringList());
    }

    // #679: the faces found in thumbnails `--fetch-thumbnails` downloads are named before it ends, so a search by name
    // finds them; the builds of the photos fetched, a batch at a time, name nothing.
    void indexFetchNamesTheFacesItFinds() {
        if (!*kNamingPython)
            QSKIP("No Python with numpy for the worker's naming (CMakeLists.txt, CHITRA_NAMING_PYTHON)");
        LibraryHome home;
        QVERIFY(home.isValid());
        const QList<const char *> names{"XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "CHITRA_INDEX_WORKER",
                                        "CHITRA_INDEX_MODEL", "CHITRA_INDEX_FACE_MODEL", "INDEX_NAMES"};
        QList<QByteArray> values;
        for (const char *name : names)
            values << qgetenv(name);
        const auto restore = qScopeGuard([&] {
            for (qsizetype i = 0; i < names.size(); ++i)
                values.at(i).isNull() ? qunsetenv(names.at(i)) : qputenv(names.at(i), values.at(i));
        });
        qputenv("XDG_DATA_HOME", home.path().toUtf8());
        qputenv("XDG_CACHE_HOME", home.filePath("cache").toUtf8());
        qputenv("XDG_CONFIG_HOME", home.filePath("config").toUtf8());
        qputenv("CHITRA_INDEX_WORKER", '"' + QByteArray(kNamingPython) + "\" \"" + sourcePath("tests/index_worker.py").toUtf8() + '"');
        qputenv("CHITRA_INDEX_MODEL", "fake 1 4");
        qputenv("CHITRA_INDEX_FACE_MODEL", "fake-faces 4 0.46");
        qputenv("INDEX_NAMES", "1");
        const QDir cache(home.filePath("cache/chitra"));
        QVERIFY(QDir().mkpath(home.filePath("chitra")) && cache.mkpath("files"));
        const auto writeFile = [](const QString &path, const QByteArray &data) {
            return QDir().mkpath(QFileInfo(path).path()) && [&] {
                QFile file(path);
                return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
            }();
        };
        // Ana's face is in "shown", whose thumbnail is here; "face0" and "face1" have only a preview.
        const QStringList ids{"face0", "face1", "shown"};
        {
            chitra::CatalogDb db(home.filePath("chitra/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (const QString &id : ids) {
                auto a = fixtures::asset(id, QStringLiteral("IMG.HEIC"), 20260710,
                                         1783641600000LL + assets.size() * 1000);
                a.width = a.height = 400;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            for (const QString &id : ids) {
                const bool shown = id == "shown";
                QVERIFY(writeFile(cache.filePath("files/" + id), shown ? "1 0 0 0\nface 1 0 0 0" : "1 0 0 0"));
                QVERIFY(db.recordCacheEntry("icloud|" + id, shown ? chitra::CacheTier::Thumb : chitra::CacheTier::Preview,
                                            "files/" + id, 1, 1));
            }
            QCOMPARE(sqlite3_exec(db.handle(), "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'ana', 'Ana');"
                                               "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud', 'c1', 'ana', 1);",
                                  nullptr, nullptr, nullptr), SQLITE_OK);
        }
        QVERIFY(writeFile(chitra::CacheManager::faceCropPath(cache.path(), "c1"), "1 1 1 1\nface 1 0 0 0"));
        const QString sidecar = home.filePath("fetch-sync");
        QVERIFY(makeFetchSidecar(sidecar));
        QVERIFY(writeFile(home.filePath("images"), "{\"face\": \"0 1 0 0\\nface 1 0 0 0\"}"));

        SingleInstance running;
        QVERIFY(running.claim());
        chitra::Backend backend(fetchingApp(sidecar));
        backend.serve(&running);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);

        QByteArray output;
        const auto index = [&](const QStringList &flags) {
            auto process = fetchingCli(QStringList{"index"} + flags, sidecar);
            const bool done = QTest::qWaitFor([&] { return ended(*process); }, 60000);
            output = process->readAllStandardOutput() + process->readAllStandardError();
            return done && process->exitCode() == 0;
        };
        const auto found = [&] {
            auto search = chitraCli({"search", "--person", "Ana", "--json"});
            if (!search->waitForFinished(15000))
                return QStringList{"timed out"};
            QStringList ids;
            for (const QJsonValue asset : QJsonDocument::fromJson(search->readAllStandardOutput()).object()["assets"].toArray())
                ids << asset["id"].toString();
            ids.sort();
            return ids;
        };
        QVERIFY2(index({"--json"}), output.constData());
        QCOMPARE(found(), QStringList{"shown"});
        QVERIFY2(index({"--fetch-thumbnails", "--json"}), output.constData());
        const QByteArray fetched = output;
        QCOMPARE(found(), (QStringList{"face0", "face1", "shown"}));
        QVERIFY2(fetched.contains("\"stage\": \"names\""), fetched.constData()); // how far it is, which the app shows
        // What became of the downloads is the last line, after the names, as without them.
        QList<QByteArray> lines = fetched.split('\n');
        lines.removeIf([](const QByteArray &line) { return !line.startsWith('{'); });
        const QJsonObject last = QJsonDocument::fromJson(lines.value(lines.size() - 1)).object();
        QCOMPARE(last["event"].toString(), QString("fetch_done"));
        QCOMPARE(last["fetched"].toInt(), 2);
        QVERIFY(fetched.indexOf("\"stage\": \"names\"") < fetched.lastIndexOf("fetch_done"));
    }

    // A stand-in for uv, which `chitra index` starts its worker with: "text" lists one photo (or
    // hangs), and reading the downloaded image needs the GPU runtime first.
    void indexFetchStopsAndReportsLikeTheBuild() {
        LibraryHome home;
        QVERIFY(home.isValid());
        const auto restore = qScopeGuard([path = qgetenv("PATH"), data = qgetenv("XDG_DATA_HOME"), cache = qgetenv("XDG_CACHE_HOME")] {
            qputenv("PATH", path);
            qputenv("XDG_DATA_HOME", data);
            cache.isNull() ? qunsetenv("XDG_CACHE_HOME") : qputenv("XDG_CACHE_HOME", cache);
        });
        qputenv("XDG_CACHE_HOME", home.filePath("cache").toUtf8());
        qputenv("PATH", home.path().toUtf8() + ':' + qgetenv("PATH"));
        qputenv("XDG_DATA_HOME", home.path().toUtf8());
        qunsetenv("CHITRA_INDEX_WORKER");
        QVERIFY(QDir().mkpath(home.filePath("chitra")));
        const QString sidecar = home.filePath("fetch-sync");
        QVERIFY(makeFetchSidecar(sidecar));
        {
            chitra::CatalogDb db(home.filePath("chitra/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            auto photo = fixtures::asset("p");
            QVERIFY(fixtures::seedAssets(db, "icloud", {photo}));
        }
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
                 "    print(json.dumps([{'source': 'icloud', 'id': 'p'}, {'source': 'icloud', 'id': 'q'}]))\n"
                 "elif '--photo=p' in args:\n"
                 "    emit(event='gpu_runtime_download')\n"
                 "    emit(event='warning', code='gpu_runtime', message='using the CPU')\n"
                 "    emit(event='start', stage='text', total=1)\n"
                 "    emit(event='progress', stage='text', done=1, total=1)\n"
                 "    emit(event='done', text={'read': 1, 'thumbnail_only': 0})\n"
                 "else:\n"
                 "    emit(event='done', provider=None, text={'read': 0, 'thumbnail_only': 2, 'others': 1})\n");
        uv.close();
        QVERIFY(uv.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        // Stopped while the photos are listed: at once, not when the list is there.
        QVERIFY(fixtures::readFile(log).isEmpty());
        QFile hanging(hang);
        QVERIFY(hanging.open(QIODevice::WriteOnly));
        auto process = fetchingCli({"index", "--fetch", "--json"}, sidecar);
        QTRY_VERIFY_WITH_TIMEOUT(fixtures::readFile(log).contains("larger medium"), 30000);
        QVERIFY2(fixtures::readFile(log).contains("run --offline --script larger medium"), fixtures::readFile(log).constData());
        process->terminate();
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
        QCOMPARE(process->exitCode(), 130);
        const QByteArray stopped = process->readAllStandardOutput();
        QCOMPARE(stopped.count("\"cancelled\""), 1);
        QVERIFY(hanging.remove());

        // What the second build has to say about the GPU runtime is passed on, once each, and how far it is.
        QVERIFY(QFile::remove(log));
        process = fetchingCli({"index", "--fetch", "--fetch-limit", "1", "--json"}, sidecar);
        QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 30000);
        QCOMPARE(process->exitCode(), 0);
        QStringList events;
        QJsonObject event;
        for (const QByteArray &line : process->readAllStandardOutput().trimmed().split('\n'))
        {
            event = QJsonDocument::fromJson(line).object();
            events << (event.value("event").toString() + ' ' + event.value("stage").toString()).trimmed();
        }
        QCOMPARE(events, (QStringList{"done", "start fetch", "gpu_runtime_download", "warning", "start text", "progress text",
                                      "progress fetch", "done", "fetch_done"}));
        // After it the text of the other photo is read, without the GPU that didn't do for the fetch.
        const QByteArray ran = fixtures::readFile(log).trimmed();
        QCOMPARE(ran.count("build --json-progress"), 3);
        QVERIFY2(ran.mid(ran.lastIndexOf('\n') + 1).startsWith("run --script build --json-progress --cpu "), ran.constData());
        // The build of "p" counts only that one: "q" is left, and nobody read the whole library again to know.
        QCOMPARE(event["remaining"].toInt(), 1);
        QCOMPARE(fixtures::readFile(log).count("larger"), 1);
        QCOMPARE(fixtures::readFile(log).count("status"), 0);
        process = fetchingCli({"index", "--fetch"}, sidecar);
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

    // `chitra import` (#238) gives the running app the files as if they were dropped on its window.
    void importAddsFilesThroughTheRunningApp() {
        QVERIFY(makeLibrary());
        const QString log = m_dataHome.filePath("upload-commands");
        QFile::remove(log);
        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertAlbum({"icloud", "alb/1", "PrimarySync", "album", "Alps & Co", "", 0, true, "ok", 1}));
        }
        QDir files(m_dataHome.path());
        QVERIFY(files.mkpath("camera"));
        QVERIFY(files.cd("camera"));
        const QString first = files.filePath("a b%20#1.jpg"), second = files.filePath("two.png");
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(first) && image.save(second));

        SingleInstance running;
        QVERIFY(running.claim());
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        QVERIFY(options.dataDir.startsWith(m_dataHome.path()) && options.cacheDir.startsWith(m_dataHome.path()));
        options.sessionDir = m_dataHome.filePath("session");
        options.syncExecutable = sidecarPath();
        options.autoStartICloud = true;
        chitra::Backend backend(options);
        backend.serve(&running);
        QTRY_VERIFY_WITH_TIMEOUT(backend.canUpload(), 15000);
        QSignalSpy activated(&running, &SingleInstance::activateRequested);
        const auto sent = [&] { return QString::fromUtf8(fixtures::readFile(log)).split('\n', Qt::SkipEmptyParts); };
        const auto import = [&](const QStringList &args) {
            auto process = chitraCli(QStringList{"import"} + args);
            return QTest::qWaitFor([&] { return ended(*process); }, 15000) ? process->exitCode() : -1;
        };

        // Nothing goes when any of it is wrong.
        QCOMPARE(import({}), 2);
        QCOMPARE(import({first, files.filePath("missing.jpg")}), 1);
        QCOMPARE(import({first, "--album", "Nowhere"}), 1);
        QCOMPARE(activated.size(), 0);

        QCOMPARE(import({first, second}), 0);
        QTRY_COMPARE_WITH_TIMEOUT(backend.uploads()->undoText(), QStringLiteral("Adding 2 files to iCloud"), 15000);
        QCOMPARE(activated.size(), 1); // the window comes forward, with Undo
        QCOMPARE(sent(), QStringList{"None " + first + ' ' + second});
        QVERIFY(backend.uploads()->undo());

        QCOMPARE(import({second, "--album", "alps & co"}), 0);
        QTRY_COMPARE_WITH_TIMEOUT(sent().size(), 2, 15000);
        QCOMPARE(sent().last(), "alb/1 " + second);
    }

    // With changes to iCloud off, the app says so at once, and doesn't keep the files for later.
    void importSaysThatChangesAreOff() {
        QVERIFY(makeLibrary());
        const QString log = m_dataHome.filePath("upload-commands"), photo = m_dataHome.filePath("new.png");
        QFile::remove(log);
        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertAlbum({"icloud", "alb/1", "PrimarySync", "album", "Alps & Co", "", 0, true, "ok", 1}));
        }
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(photo));
        // As the real chitra-sync with writes off: signed in, and no capability.
        const QString readOnly = fakeSidecar(m_dataHome.path(), "serve(auth_resume=lambda msg: auth())\n", "read-only-sync");
        QVERIFY(!readOnly.isEmpty());
        qputenv("CHITRA_ICLOUD_WRITES", "false");
        const auto restore = qScopeGuard([] { qunsetenv("CHITRA_ICLOUD_WRITES"); });
        SingleInstance running;
        QVERIFY(running.claim());
        chitra::Backend::Options options = chitra::Backend::defaultOptions();
        QVERIFY(options.dataDir.startsWith(m_dataHome.path()) && options.cacheDir.startsWith(m_dataHome.path()));
        options.sessionDir = m_dataHome.filePath("session");
        options.syncExecutable = readOnly;
        options.autoStartICloud = true;
        chitra::Backend backend(options);
        backend.serve(&running);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);
        for (const QStringList &args : {QStringList{"import", photo}, QStringList{"import", photo, "--album", "alb/1"}}) {
            backend.clearNotice();
            auto process = chitraCli(args);
            QTRY_VERIFY_WITH_TIMEOUT(ended(*process), 15000);
            QCOMPARE(process->exitCode(), 0);
            QTRY_VERIFY_WITH_TIMEOUT(backend.errorMessage().startsWith("Changes to iCloud are off."), 15000);
        }
        QVERIFY(!QFile::exists(log));
    }

    // With no app running it starts one, which adds the files once it is connected and has read its albums.
    void importStartsTheApp() {
        QVERIFY(makeLibrary());
        const QString log = m_dataHome.filePath("upload-commands"), photo = m_dataHome.filePath("new.png");
        QFile::remove(log);
        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertAlbum({"icloud", "alb/1", "PrimarySync", "album", "Alps & Co", "", 0, true, "ok", 1}));
        }
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(photo));
        QVERIFY(!SingleInstance::isRunning());
        // Albums can't be added to yet when the library can (and the files aren't refused for it).
        QVERIFY(mark("hold-albums"));
        const auto clean = qScopeGuard([&] {
            for (const char *file : {"hold-albums", "albums-held", "open-albums"})
                QFile::remove(m_dataHome.filePath(file));
        });
        qputenv("OMARCHY_LOOK_SCREENSHOT", m_dataHome.filePath("import.png").toUtf8()); // and it quits, should this test fail
        qputenv("OMARCHY_LOOK_DELAY_MS", "25000");
        auto process = fetchingCli({"import", photo, "--album", "alb/1"}, sidecarPath());
        const bool finished = process->waitForFinished(15000);
        qunsetenv("OMARCHY_LOOK_SCREENSHOT");
        qunsetenv("OMARCHY_LOOK_DELAY_MS");
        QVERIFY(finished);
        QCOMPARE(process->exitCode(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(m_dataHome.filePath("albums-held")), 20000);
        QTest::qWait(300);
        QVERIFY(mark("open-albums"));
        QTRY_COMPARE_WITH_TIMEOUT(QString::fromUtf8(fixtures::readFile(log)).trimmed(), "alb/1 " + photo, 20000);
        const uint app = QDBusConnection::sessionBus().interface()->servicePid(SingleInstance::serviceName());
        QVERIFY(app > 0);
        QCOMPARE(::kill(pid_t(app), SIGTERM), 0);
        QTRY_VERIFY_WITH_TIMEOUT(!SingleInstance::isRunning(), 30000);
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

    // #620: `status` and `stop` see what goes on without a window, and start nothing themselves.
    void statusAndStopWithTheAppAndWithout() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(mark("work"));
        const auto cli = [this](const QStringList &args) {
            auto process = fetchingCli(args, fetchSidecarPath());
            finish(*process);
            return process;
        };
        const auto json = [&] { return output(*cli({"status", "--json"})); };
        QVERIFY(QDir(m_dataHome.path()).mkpath("config/chitra"));

        QJsonObject none = json();
        QCOMPARE(none.value("window"), QJsonValue(false));
        QCOMPARE(none.value("working"), QJsonValue(false));
        QCOMPARE(none.value("after_close"), QJsonValue(true));
        QCOMPARE(none.value("waiting_for").toArray(), QJsonArray());
        const QJsonObject idle{{"phase", ""}, {"done", 0}, {"total", 0}};
        QCOMPARE(none.value("sync").toObject().value("pass").toObject(), idle);
        auto process = cli({"stop"});
        QCOMPARE(process->exitCode(), 0);
        QCOMPARE(process->readAllStandardOutput(), QByteArray("Nothing is going on.\n"));
        QCOMPARE(journal(), QStringList()); // neither started a sidecar

        {
            chitra::CatalogDb db(m_dataHome.filePath("chitra/catalog.db"));
            QVERIFY(db.open());
            QCOMPARE(sqlite3_exec(db.handle(),
                                  "INSERT INTO upload_queue (path, state, created_ms) VALUES ('/a', 'queued', 1), ('/b', 'queued', 1), ('/c', 'failed', 1);"
                                  "INSERT INTO pending_deletions VALUES ('icloud', 'ok', 1), ('icloud', 'bad', 0);",
                                  nullptr, nullptr, nullptr), SQLITE_OK);
        }
        {
            chitra::Backend backend(fetchingApp(fetchSidecarPath()));
            QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);
            QCOMPARE(json().value("window"), QJsonValue(true));
            process = cli({"stop"});
            QCOMPARE(process->exitCode(), 1);
            QVERIFY(process->readAllStandardError().contains("Chitra is open"));
            QCOMPARE(chitra::syncserver::stop(m_dataHome.filePath("chitra")), chitra::syncserver::Stop::AppOpen);
            QCOMPARE(backend.authState(), QStringLiteral("authenticated"));
        }
        QVERIFY(!sidecarsGone());

        QVERIFY(mark("chitra/sign-in-needed", "session_expired"));
        QVERIFY(mark("config/chitra/config.toml", "[icloud]\nwork_after_close = false\n"));
        QSettings(m_dataHome.filePath("chitra/settings.ini"), QSettings::IniFormat).setValue("icloud/sync_paused", true);
        const QJsonObject some = json();
        QCOMPARE(some.value("window"), QJsonValue(false));
        QCOMPARE(some.value("working"), QJsonValue(true));
        QCOMPARE(some.value("after_close"), QJsonValue(false));
        QCOMPARE(some.value("held_deletions"), QJsonValue(1));
        QCOMPARE(some.value("waiting_for").toArray(), (QJsonArray{"sign_in", "deletions"}));
        QCOMPARE(some.value("uploads").toObject(), (QJsonObject{{"running", true}, {"left", 2}, {"failed", 1}}));
        QCOMPARE(some.keys(), none.keys());
        const QJsonObject sync = some.value("sync").toObject();
        QCOMPARE(sync.keys(), none.value("sync").toObject().keys());
        QCOMPARE(sync.value("running"), QJsonValue(true));
        QCOMPARE(sync.value("paused"), QJsonValue(true));
        QCOMPARE(sync.value("done"), QJsonValue(20));
        QCOMPARE(sync.value("total"), QJsonValue(80));
        const QByteArray text = cli({"status"})->readAllStandardOutput();
        for (const char *line : {"The Chitra window is closed. Work continues", "Syncing with iCloud (20 of 80)", "Uploading: 2 files left",
                                 "1 upload failed", "needs you to sign in", "1 deletion from iCloud held", "Sync is paused",
                                 "Work ends with the window"})
            QVERIFY2(text.contains(line), text);
        QCOMPARE(some.value("posting"), QJsonValue(false));
        QVERIFY(!text.contains("Posting"));

        // Only a post to a Shared Album is left (#632): that is work too.
        QVERIFY(mark("posting"));
        QVERIFY(QFile::remove(m_dataHome.filePath("work")));
        const QJsonObject post = json();
        QCOMPARE(post.value("posting"), QJsonValue(true));
        QCOMPARE(post.value("working"), QJsonValue(true));
        QCOMPARE(post.value("sync").toObject().value("running"), QJsonValue(false));
        QCOMPARE(post.value("uploads").toObject().value("running"), QJsonValue(false));
        const QByteArray posting = cli({"status"})->readAllStandardOutput();
        for (const char *line : {"The Chitra window is closed. Work continues", "\n  Posting to a Shared Album\n"})
            QVERIFY2(posting.contains(line), posting);

        process = cli({"stop"});
        QVERIFY2(process->exitCode() == 0, process->readAllStandardError());
        QVERIFY(sidecarsGone()); // by the time it returns
        QCOMPARE(journal().filter(QRegularExpression("^start$")).size(), 1);
        QCOMPARE(json().value("working"), QJsonValue(false));
        QCOMPARE(json().value("uploads").toObject().value("left"), QJsonValue(2));
        QSettings(m_dataHome.filePath("chitra/settings.ini"), QSettings::IniFormat).remove("icloud/sync_paused");
        QVERIFY(QFile::remove(m_dataHome.filePath("config/chitra/config.toml")));

        QCOMPARE(cli({"stop", "now"})->exitCode(), 2);
        QCOMPARE(cli({"status", "--help"})->exitCode(), 0);
    }

    // #641
    void theIndexGoesOnWithoutTheWindowUntilItIsDone() {
        IndexedAlone lib;
        QVERIFY(lib.init());
        lib.open();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 1, 30000);
        QVERIFY(!lib.alone());
        lib.close();
        QVERIFY(lib.alone()); // whoever comes next sees it
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 2, 30000);
        const QJsonObject status = lib.status();
        QCOMPARE(status.value("window"), QJsonValue(false));
        QCOMPARE(status.value("working"), QJsonValue(true));
        QCOMPARE(status.value("index").toObject(),
                 (QJsonObject{{"running", true}, {"phase", "fetch"}, {"done", 0}, {"total", 1}, {"waiting_for", ""}}));

        // The app comes back: it goes on itself, and the other is gone by then.
        lib.open();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 3, 30000);
        QVERIFY(!lib.alone());
        QVERIFY(lib.app->autoIndex()->isWorking());
        lib.close();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 4, 30000);

        // It is there once more, and finishes.
        QVERIFY(QFile::remove(lib.home.filePath("hold")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.alone(), 30000);
        QCOMPARE(lib.journal("downloaded display held"), 1);
        QTRY_COMPARE_WITH_TIMEOUT(lib.journal(" stop"), lib.journal(" start"), 15000); // no sidecar is left either
        QCOMPARE(lib.index(), (QJsonObject{{"running", false}, {"phase", ""}, {"done", 0}, {"total", 0}, {"waiting_for", ""}}));
        auto search = chitraCli({"search", "--ocr", "fineprint", "--json"});
        QCOMPARE(finish(*search), 0);
        QCOMPARE(output(*search).value("total").toInt(), 1);

        // Nothing is left: closing the app starts nothing.
        const int servers = lib.journal(" start");
        lib.open();
        QTRY_COMPARE_WITH_TIMEOUT(lib.app->authState(), QStringLiteral("authenticated"), 15000);
        lib.close();
        QCOMPARE(lib.started, 2); // as before
        QCOMPARE(lib.journal(" start"), servers + 1); // the app's
        QCOMPARE(lib.asked(), 4);
    }

    void theIndexWithoutTheWindowStopsWhenToldOrUnplugged() {
        IndexedAlone lib;
        QVERIFY(lib.init());
        lib.open();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 1, 30000);
        lib.close();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 2, 30000);
        auto stop = chitraCli({"stop"});
        QCOMPARE(finish(*stop), 0);
        QCOMPARE(stop->readAllStandardOutput(), QByteArray("Stopped. Chitra continues from there the next time it starts.\n"));
        QVERIFY(!lib.alone());
        QCOMPARE(lib.index().value("waiting_for"), QJsonValue("app"));
        auto again = chitraCli({"stop"});
        QCOMPARE(finish(*again), 0);

        lib.open();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 3, 30000); // from there: the photos here were looked at
        lib.close();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 4, 30000);
        QVERIFY(lib.plugIn(false));
        QVERIFY(QFile::remove(lib.home.filePath("hold")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.alone(), 30000);
        QCOMPARE(lib.index().value("waiting_for"), QJsonValue("battery"));
        auto text = chitraCli({"status"});
        finish(*text);
        QVERIFY(text->readAllStandardOutput().contains("battery is low"));
        lib.open();
        QTRY_COMPARE_WITH_TIMEOUT(lib.app->autoIndex()->state(), QStringLiteral("battery"), 15000);
        lib.close();
        QCOMPARE(lib.started, 2); // as before

        QVERIFY(lib.plugIn(true));
        lib.open();
        QTRY_VERIFY_WITH_TIMEOUT(lib.app->autoIndex()->state() == "idle" && lib.app->autoIndex()->waitingFor().isEmpty(), 30000);
        QCOMPARE(lib.asked(), 4);
    }

    // #841: it stops for a moment to go on gently, and isn't over then.
    void theIndexWithoutTheWindowGoesOnWhenUnplugged() {
        IndexedAlone lib;
        QVERIFY(lib.init());
        lib.open();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 1, 30000);
        lib.close();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 2, 30000);
        QVERIFY(lib.plugIn(false, 80));
        QVERIFY(QFile::remove(lib.home.filePath("hold")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.alone(), 30000);
        QCOMPARE(lib.index().value("waiting_for"), QJsonValue(""));
        QFile log(lib.options.dataDir + "/index-after-close.log");
        QVERIFY(log.open(QIODevice::ReadOnly));
        const QByteArray said = log.readAll();
        QVERIFY2(said.contains("--gentle"), said);
    }

    // Until it is gone, a library is neither removed nor migrated.
    void theIndexWithoutTheWindowEndsBeforeTheLibraryChanges() {
        IndexedAlone lib;
        QVERIFY(lib.init());
        lib.open();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 1, 30000);
        lib.close();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), 2, 30000);
        bool gone = false;
        QPointer<chitra::Backend> app;
        lib.open();
        app = lib.app.get();
        QObject::connect(app, &chitra::Backend::authChanged, app, [&] {
            if (app->authState() == "clearing_library")
                gone = !lib.alone();
        });
        app->signOut(true);
        QTRY_COMPARE_WITH_TIMEOUT(app->authState(), QStringLiteral("clearing_library"), 30000);
        QVERIFY(gone);
        QCOMPARE(lib.asked(), 2);
        lib.close();
        QCOMPARE(lib.started, 1);
        // A chitra-sync migrates an older library as it starts, as the app does; only the run may not. One the app
        // started late goes on after it closes (#666), so the old library goes in once that has ended.
        QTRY_VERIFY_WITH_TIMEOUT(!chitra::syncserver::isAtWork(lib.options.dataDir), 30000);

        chitra::indexafterclose::start(lib.options.program);
        QVERIFY(lib.alone());
        const QString path = lib.home.filePath("old/catalog.db");
        QVERIFY(QDir(lib.home.path()).mkpath("old"));
        QVector<chitra::MigrationStep> steps = chitra::SchemaMigrations::load(chitra::SchemaMigrations::defaultDirectory());
        steps.removeLast();
        sqlite3 *raw = nullptr;
        QCOMPARE(sqlite3_open(path.toUtf8().constData(), &raw), SQLITE_OK);
        QCOMPARE(chitra::SchemaMigrations::migrate(raw, path, steps).status, chitra::MigrationOutcome::Status::Migrated);
        QCOMPARE(sqlite3_close(raw), SQLITE_OK);
        for (const char *suffix : {"-wal", "-shm"})
            QFile::remove(lib.options.dataDir + "/catalog.db" + suffix);
        QVERIFY(QFile::remove(lib.options.dataDir + "/catalog.db") && QFile::rename(path, lib.options.dataDir + "/catalog.db"));
        { // A command doesn't (#704): it leaves the run and the library as they are.
            chitra::CatalogDb db(lib.options.dataDir + "/catalog.db");
            QString error;
            QVERIFY(!db.upgradeAndOpenReadOnly(&error, [&] { return chitra::whatElseUsesTheLibrary(lib.options.dataDir); }));
            QVERIFY2(error.startsWith("Getting search ready from before the update is at work"), qPrintable(error));
            QCOMPARE(db.migrationOutcome().status, chitra::MigrationOutcome::Status::Busy);
            QVERIFY(lib.alone());
            QVERIFY(chitra::SchemaMigrations::listBackups(lib.options.dataDir + "/catalog.db").isEmpty());
        }
        chitra::CatalogDb db(lib.options.dataDir + "/catalog.db");
        QVERIFY(db.open());
        QCOMPARE(db.migrationOutcome().status, chitra::MigrationOutcome::Status::Migrated);
        QVERIFY(!lib.alone());
    }

    // What it may not do: take the room of what the user opened, ask a second time without a session,
    // or run at all once the settings forbid it.
    void theIndexWithoutTheWindowKeepsToItsLimits() {
        IndexedAlone lib;
        QVERIFY(lib.init());
        const auto run = [&] {
            auto process = chitraCli({"index-after-close"});
            return finish(*process);
        };
        QVERIFY(lib.write("config/chitra/config.toml", "[icloud]\nwork_after_close = false\n"));
        QCOMPARE(run(), 0);
        QVERIFY(lib.write("config/chitra/config.toml", {}) && lib.write("chitra/library-removal", {}));
        QCOMPARE(run(), 0);
        QVERIFY(QFile::remove(lib.home.filePath("chitra/library-removal")));
        if (getuid() != 0) { // who can read anything
            QVERIFY(QFile::setPermissions(lib.home.filePath("config/chitra/config.toml"), {}));
            QCOMPARE(run(), 0);
            QVERIFY(QFile::setPermissions(lib.home.filePath("config/chitra/config.toml"), QFile::ReadOwner | QFile::WriteOwner));
        }
        QVERIFY(!QFile::exists(lib.options.dataDir + "/index.db"));

        QVERIFY(lib.write("config/chitra/config.toml", "[cache]\nlimit_gb = 1\n"));
        const auto opened = [&](qint64 bytes) {
            chitra::CatalogDb db(lib.options.dataDir + "/catalog.db");
            return db.open() && db.recordCacheEntry("icloud|p0", chitra::CacheTier::Display, "thumb/p0", bytes, QDateTime::currentMSecsSinceEpoch());
        };
        QVERIFY(opened(3'000'000'000));
        QCOMPARE(run(), 0);
        QVERIFY(QFile::exists(lib.options.dataDir + "/index.db")); // the photos here were looked at
        QCOMPARE(lib.asked(), 0);
        QCOMPARE(lib.index().value("waiting_for"), QJsonValue("room"));

        QVERIFY(opened(1) && lib.write("auth", "session_expired"));
        QCOMPARE(run(), 0);
        QCOMPARE(lib.journal("command auth_resume"), 1);
        QCOMPARE(lib.asked(), 0);
        QCOMPARE(lib.index().value("waiting_for"), QJsonValue("offline"));
        QVERIFY(lib.write("chitra/sign-in-needed", "session_expired")); // as the real one leaves it
        QCOMPARE(run(), 0);
        QCOMPARE(lib.journal("command auth_resume"), 1);
    }

    // A sidecar that works on after Chitra was updated is stopped before its catalog is migrated, and
    // only then: not when there is nothing to migrate, nor while a window uses it.
    void aServerLeftRunningIsStoppedBeforeAMigration() {
        QVERIFY(makeFetchLibrary());
        QVERIFY(mark("work"));
        const QString path = m_dataHome.filePath("chitra/catalog.db");
        QVector<chitra::MigrationStep> steps = chitra::SchemaMigrations::load(chitra::SchemaMigrations::defaultDirectory());
        steps.removeLast();
        const auto makeOld = [&] {
            for (const char *suffix : {"", "-wal", "-shm"})
                QFile::remove(path + suffix);
            sqlite3 *raw = nullptr;
            return sqlite3_open(path.toUtf8().constData(), &raw) == SQLITE_OK
                && chitra::SchemaMigrations::migrate(raw, path, steps).status == chitra::MigrationOutcome::Status::Migrated
                && sqlite3_close(raw) == SQLITE_OK;
        };
        const auto open = [&] {
            chitra::CatalogDb db(path);
            return db.open() ? db.migrationOutcome().status : chitra::MigrationOutcome::Status::Failed;
        };
        for (const bool outdated : {false, true}) { // one that can't be asked gets a SIGTERM
            QVERIFY(!outdated || mark("outdated"));
            {
                chitra::Backend backend(fetchingApp(fetchSidecarPath()));
                QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);
            }
            QVERIFY(!sidecarsGone());
            QCOMPARE(open(), chitra::MigrationOutcome::Status::UpToDate);
            QVERIFY(!sidecarsGone());
            QVERIFY(makeOld());
            QCOMPARE(open(), chitra::MigrationOutcome::Status::Migrated);
            QVERIFY(sidecarsGone());
        }

        // A command upgrades only alone, and stops nothing (#704): not under a window, which may have no sidecar,
        // nor under a server, which may serve one.
        const QString data = m_dataHome.filePath("chitra");
        const auto command = [&] {
            chitra::CatalogDb db(path);
            QString error;
            if (db.upgradeAndOpenReadOnly(&error, [&] { return chitra::whatElseUsesTheLibrary(data); }))
                return QStringLiteral("upgraded");
            return db.migrationOutcome().status == chitra::MigrationOutcome::Status::Busy ? error : QStringLiteral("failed: ") + error;
        };
        const auto unchanged = [&] {
            sqlite3 *raw = nullptr;
            const bool same = sqlite3_open_v2(path.toUtf8().constData(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
                && chitra::SchemaMigrations::userVersion(raw) == steps.last().version;
            sqlite3_close(raw);
            return same;
        };
        qsizetype backups = chitra::SchemaMigrations::listBackups(path).size();
        QVERIFY(makeOld());
        {
            SingleInstance window;
            QVERIFY(window.claim());
            const QString error = command();
            QVERIFY2(error.startsWith("A Chitra window from before the update is at work on the photo library"), qPrintable(error));
            QVERIFY2(!error.contains('\n'), qPrintable(error));
            QVERIFY(unchanged());
        }
        QVERIFY(QFile::remove(m_dataHome.filePath("outdated")));
        {
            chitra::Backend backend(fetchingApp(fetchSidecarPath()));
            QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QStringLiteral("authenticated"), 15000);
            QCOMPARE(chitra::SchemaMigrations::listBackups(path).size(), backups + 1); // the window upgraded that one
            backups += 1;
            QVERIFY(makeOld());
            // The server says a window has it, which may be on another session bus, out of SingleInstance's sight (#729).
            const QString error = command();
            QVERIFY2(error.startsWith("A Chitra window from before the update is at work on the photo library"), qPrintable(error));
            QVERIFY(unchanged());
            { // Nor does a newer window there upgrade it under this one: it says Chitra is open, and Retry starts it again.
                chitra::CatalogDb db(path);
                QString openError;
                QVERIFY(!db.open(&openError));
                QCOMPARE(openError, QStringLiteral("Chitra is already open with this library."));
                QCOMPARE(db.migrationOutcome().status, chitra::MigrationOutcome::Status::Busy);
                chitra::Backend::Options options = fetchingApp(fetchSidecarPath());
                options.arguments = {QStringLiteral("--sign-in"), QStringLiteral("/photos/a.jpg")};
                chitra::Backend newer(options);
                QCOMPARE(newer.authState(), QStringLiteral("already_open"));
                QCOMPARE(newer.errorMessage(), QString()); // said once, not in a notice too
                // Started again as this one was (--sign-in, files), by Retry and by R, which can't sync here.
                QSignalSpy relaunched(&newer, &chitra::Backend::relaunchRequested);
                newer.retryAuth();
                QCOMPARE(relaunched.size(), 1);
                QCOMPARE(relaunched.first().first().toStringList(), options.arguments);
                newer.refreshNow();
                QCOMPARE(relaunched.size(), 2);
                QCOMPARE(relaunched.last().first().toStringList(), options.arguments);
            }
            QVERIFY(unchanged());
            QCOMPARE(chitra::SchemaMigrations::listBackups(path).size(), backups);
            QVERIFY(!sidecarsGone());
            QCOMPARE(backend.authState(), QStringLiteral("authenticated"));
        }
        QCOMPARE(chitra::SchemaMigrations::listBackups(path).size(), backups);
        QCOMPARE(open(), chitra::MigrationOutcome::Status::Migrated); // the window's own open ends it
        QVERIFY(sidecarsGone());

        // One that closed its socket and hasn't let go of the library: nothing is migrated under it.
        QVERIFY(makeOld());
        const int lock = ::open(qPrintable(data + "/chitra-sync.lock"), O_RDWR | O_CLOEXEC);
        QCOMPARE(::flock(lock, LOCK_EX | LOCK_NB), 0);
        QVERIFY(command().startsWith("chitra-sync from before the update"));
        QVERIFY(unchanged());
        {
            chitra::CatalogDb db(path);
            QString error;
            QVERIFY(!db.open(&error));
            QVERIFY2(error.contains("still at work"), qPrintable(error));
            QCOMPARE(db.migrationOutcome().status, chitra::MigrationOutcome::Status::Failed);
            QVERIFY(db.migrationOutcome().backupPath.isEmpty());
        }
        ::close(lock);
        QCOMPARE(chitra::syncserver::stop(data), chitra::syncserver::Stop::NotRunning);
        QCOMPARE(command(), QStringLiteral("upgraded")); // and this time it is, by a command alone
        QVERIFY(QFile::remove(data + "/chitra-sync.lock"));
        QCOMPARE(chitra::syncserver::stop(data), chitra::syncserver::Stop::NotRunning);
        QVERIFY(!QFile::exists(data + "/chitra-sync.lock"));
        QVERIFY(makeLibrary()); // for the tests after this one
    }

    // The first start after an update migrates the catalog: `propose` leaves that to the app it
    // starts, instead of refusing a library only this version can't read yet.
    void proposeStartsTheAppOnACatalogToMigrate() {
        QVERIFY(QFile::exists(sidecarPath()) || makeLibrary());
        LibraryHome home;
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

CHITRA_TEST_CLASS_IN_PARTS(SingleInstanceTests, 2)

int main(int argc, char *argv[]) {
    const QByteArray mode = argc > 1 ? argv[1] : "";
    if (mode == "--claim" || mode == "--forward" || mode == "--stall") {
        QCoreApplication app(argc, argv);
        return runChild(app.arguments());
    }
    QGuiApplication app(argc, argv); // for Backend
    return chitra_test_runner::run(argc, argv);
}

#include "single_instance_tests.moc"
