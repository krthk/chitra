// Core tests: sync. Run with `chitra_tests SyncTests [testFunction...]`.
#include "chitra_test_support.h"
#include "source_dir.h"
#include "albumpicker.h"
#include "albumproposal.h"
#include "infopanel.h"
#include "syncbridge.h"
#include "thumbimageprovider.h"
#include "uploadcontroller.h"

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

// The library's server as far as a test plays it (docs/sync-protocol.md): a socket beside the
// catalog that the test answers itself, line by line, while the app's event loop runs.
class ServerSocket {
public:
    explicit ServerSocket(const QString &dir) {
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const QByteArray path = QFile::encodeName(dir + "/chitra-sync.sock");
        if (path.size() >= qsizetype(sizeof addr.sun_path))
            return;
        memcpy(addr.sun_path, path.constData(), size_t(path.size()) + 1);
        m_listener = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (::bind(m_listener, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0 || ::listen(m_listener, 4) != 0) {
            ::close(m_listener);
            m_listener = -1;
        }
    }
    ~ServerSocket() {
        hangUp();
        if (m_listener >= 0)
            ::close(m_listener);
    }
    bool listening() const { return m_listener >= 0; }
    bool accept() {
        if (!readable(m_listener))
            return false;
        m_conn = ::accept4(m_listener, nullptr, nullptr, SOCK_CLOEXEC);
        m_buffer.clear();
        m_ended = false;
        return m_conn >= 0;
    }
    // The next line, without its newline; empty once the client has closed its side (ended()).
    QByteArray readLine() {
        while (!m_buffer.contains('\n') && !m_ended && readable(m_conn)) {
            char data[4096];
            const ssize_t n = ::read(m_conn, data, sizeof data);
            if (n <= 0)
                m_ended = true;
            else
                m_buffer.append(data, n);
        }
        const qsizetype end = m_buffer.indexOf('\n');
        if (end < 0)
            return {};
        const QByteArray line = m_buffer.left(end);
        m_buffer.remove(0, end + 1);
        return line;
    }
    QJsonObject readCommand() { return QJsonDocument::fromJson(readLine()).object(); }
    bool ended() const { return m_ended && !m_buffer.contains('\n'); }
    bool send(const QByteArray &data) { return ::send(m_conn, data.constData(), size_t(data.size()), MSG_NOSIGNAL) == data.size(); }
    void hangUp() {
        if (m_conn >= 0)
            ::close(m_conn);
        m_conn = -1;
    }

private:
    // Runs the event loop until ``fd`` has something to read, within a generous guard.
    static bool readable(int fd) {
        const QDeadlineTimer guard(10000);
        while (!guard.hasExpired()) {
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, 10) > 0)
                return true;
            QCoreApplication::processEvents();
        }
        return false;
    }

    int m_listener = -1;
    int m_conn = -1;
    QByteArray m_buffer;
    bool m_ended = false;
};

// A `chitra-sync` whose `start` only counts its runs and exits with ``code``; it starts no server.
QString countingStarter(const QTemporaryDir &dir, int code) {
    const QString path = dir.filePath("starter");
    if (!write(path, QStringLiteral("#!/bin/sh\necho \"$1\" >> '%1.runs'\nexit %2\n").arg(path).arg(code).toUtf8())
        || !QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
        return {};
    return path;
}

} // namespace

class SyncTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    // #661: the app talks to the library's server over its socket itself. Its first line says who
    // it is, the commands it sent before the welcome follow in order, `#` lines are its log, and
    // `=0` ends the connection quietly. A server that listens is never started again.
    void theSocketCarriesTheProtocol() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 1 << 20);
        ServerSocket server(dir.path());
        QVERIFY(server.listening());
        const QString starter = countingStarter(dir, 1);
        QVERIFY(!starter.isEmpty());
        chitra::ICloudSource source(&db, &cache, dir.filePath("session"), starter);
        QSignalSpy logs(&source, &chitra::ICloudSource::debugLogLine);
        QSignalSpy errors(&source, &chitra::ICloudSource::errorOccurred);
        source.start(true);
        QVERIFY(source.isRunning());
        QVERIFY(server.accept());
        QCOMPARE(server.readCommand(), (QJsonObject{
            {"role", "app"}, {"db", QFileInfo(dir.filePath("catalog.db")).absoluteFilePath()},
            {"cache_dir", QFileInfo(dir.filePath("cache")).absoluteFilePath()},
            {"session_dir", QFileInfo(dir.filePath("session")).absoluteFilePath()}}));
        QVERIFY(server.send("welcome\n#Resuming the saved session\n"));
        const QJsonObject hello = server.readCommand();
        QCOMPARE(hello.value("cmd").toString(), QString("hello"));
        QCOMPARE(hello.value("protocol").toInt(), chitra::kSyncProtocolVersion);
        QCOMPARE(server.readCommand().value("cmd").toString(), QString("auth_resume"));
        QVERIFY(server.send(QJsonDocument(QJsonObject{{"event", "hello"}, {"id", hello.value("id")}, {"ok", true}})
                                .toJson(QJsonDocument::Compact) + "\n"
                            + R"({"event": "auth_state", "state": "authenticated", "apple_id": "", "hint": ""})" "\n"));
        QTRY_COMPARE(source.authState(), QString("authenticated"));
        QVERIFY(logs.contains(QVariantList{QString("Resuming the saved session")}));
        // A command now goes straight out.
        source.refresh();
        QCOMPARE(server.readCommand().value("cmd").toString(), QString("sync_start"));

        QVERIFY(server.send("=0\n"));
        QTRY_VERIFY(!source.isRunning());
        QCOMPARE(source.authState(), QString("offline"));
        QCOMPARE(errors.size(), 0);
        QVERIFY(!QFile::exists(starter + ".runs"));
    }

    // A server that ends a connection with a failure, or without saying how (a crash), stops sync
    // with a message; the app's photos stay.
    void aConnectionThatEndsBadlyStopsSync() {
        for (const QByteArray &ending : {QByteArray("=1\n"), QByteArray()}) {
            QTemporaryDir dir;
            chitra::CatalogDb db(dir.filePath("catalog.db"));
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, dir.filePath("cache"), 1 << 20);
            ServerSocket server(dir.path());
            QVERIFY(server.listening());
            chitra::ICloudSource source(&db, &cache, dir.filePath("session"), countingStarter(dir, 1));
            QSignalSpy errors(&source, &chitra::ICloudSource::errorOccurred);
            source.start(false);
            QVERIFY(server.accept());
            QVERIFY(!server.readLine().isEmpty());
            QVERIFY(server.send("welcome\n" + ending));
            QCOMPARE(server.readCommand().value("cmd").toString(), QString("hello"));
            server.hangUp();
            QTRY_VERIFY(!source.isRunning());
            QCOMPARE(source.authState(), QString("offline"));
            QCOMPARE(errors.size(), 1);
        }
    }

    // Nobody listens: the app runs `start` and connects again, three times at most. Where the
    // library's file system can't hold a server, it says so instead of "stopped unexpectedly".
    void withoutAServerTheAppRunsStart() {
        for (const int code : {0, 4}) {
            QTemporaryDir dir;
            chitra::CatalogDb db(dir.filePath("catalog.db"));
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, dir.filePath("cache"), 1 << 20);
            const QString starter = countingStarter(dir, code); // a 0 that leaves nobody listening
            chitra::ICloudSource source(&db, &cache, dir.filePath("session"), starter);
            QSignalSpy logs(&source, &chitra::ICloudSource::debugLogLine);
            QSignalSpy errors(&source, &chitra::ICloudSource::errorOccurred);
            source.start(true);
            QTRY_VERIFY(!source.isRunning());
            QCOMPARE(readFile(starter + ".runs"), code == 0 ? QByteArray("start\nstart\nstart\n") : QByteArray("start\n"));
            QCOMPARE(source.authState(), code == 4 ? QString("library_not_lockable") : QString("offline"));
            QCOMPARE(errors.size(), code == 4 ? 0 : 1);
            if (code == 0)
                QVERIFY(logs.contains(QVariantList{QString("The chitra-sync server ended as soon as it started")}));
        }
    }

    // #639: a second app, on another session bus, is turned away by the library's server. It says
    // that Chitra is already open, and only the user makes it connect again.
    void aSecondAppSaysChitraIsAlreadyOpen() {
        QTemporaryDir dir;
        const QString script = dir.filePath("refusing-sync");
        QVERIFY(write(script, R"(#!/bin/sh
echo "$1" >> "$0.runs"
read -r line
echo '{"event": "error", "code": "app_connected", "message": "Chitra is already connected to this library"}'
exit 1
)"));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE(backend.authState(), QString("already_open"));
        QCOMPARE(backend.errorMessage(), QString("Chitra is already open with this library."));
        backend.onWindowActivated(); // would start to resume at once
        QCOMPARE(backend.authState(), QString("already_open"));
        QCOMPARE(readFile(script + ".runs"), QByteArray("serve\n"));
        backend.refreshNow(); // R, say after closing the other window
        QCOMPARE(backend.authState(), QString("resuming"));
        QTRY_COMPARE(backend.authState(), QString("already_open"));
        QCOMPARE(readFile(script + ".runs"), QByteArray("serve\nserve\n"));
    }

    // Leaving takes a bounded time, whether the server never answers or `start` is still waiting
    // (for a server on its way out): the app sends `shutdown`, closes its side, and goes.
    void leavingIsBounded() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 1 << 20);
        {
            ServerSocket server(dir.path());
            QVERIFY(server.listening());
            chitra::ICloudSource source(&db, &cache, dir.filePath("session"), countingStarter(dir, 1));
            QSignalSpy errors(&source, &chitra::ICloudSource::errorOccurred);
            source.start(false);
            QVERIFY(server.accept());
            QVERIFY(!server.readLine().isEmpty());
            QVERIFY(server.send("welcome\n"));
            QCOMPARE(server.readCommand().value("cmd").toString(), QString("hello"));
            QElapsedTimer took;
            took.start();
            source.stop(); // the test answers nothing meanwhile
            QVERIFY2(took.elapsed() < 10000, qPrintable(QString::number(took.elapsed())));
            QVERIFY(!source.isRunning());
            QCOMPARE(server.readCommand().value("cmd").toString(), QString("shutdown"));
            QCOMPARE(server.readLine(), QByteArray());
            QVERIFY(server.ended());
            QCOMPARE(errors.size(), 0);
        }
        QVERIFY(QFile::remove(dir.filePath("chitra-sync.sock")));
        const QString waiting = dir.filePath("waiting-starter");
        QVERIFY(write(waiting, "#!/bin/sh\ncat > /dev/null\nexit 0\n")); // until its stdin closes, as start.py
        QVERIFY(QFile::setPermissions(waiting, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        chitra::ICloudSource source(&db, &cache, dir.filePath("session"), waiting);
        QSignalSpy errors(&source, &chitra::ICloudSource::errorOccurred);
        source.start(false);
        QElapsedTimer took;
        took.start();
        source.stop();
        QVERIFY2(took.elapsed() < 10000, qPrintable(QString::number(took.elapsed())));
        QVERIFY(!source.isRunning());
        QCOMPARE(errors.size(), 0);
    }

    // Sign Out while offline, then close the window at once: the app leaves before the server's
    // welcome has been read, and sign_out still reaches the server, or the saved session would
    // resume on the next launch.
    void leavingBeforeTheWelcomeSendsWhatWaits() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 1 << 20);
        ServerSocket server(dir.path());
        QVERIFY(server.listening());
        chitra::ICloudSource source(&db, &cache, dir.filePath("session"), countingStarter(dir, 1));
        QSignalSpy errors(&source, &chitra::ICloudSource::errorOccurred);
        source.signOut();
        QVERIFY(source.isRunning());
        QVERIFY(server.accept());
        QVERIFY(!server.readLine().isEmpty());
        QVERIFY(server.send("welcome\n")); // which the app hasn't read when it leaves
        QElapsedTimer took;
        took.start();
        source.stop();
        QVERIFY2(took.elapsed() < 10000, qPrintable(QString::number(took.elapsed())));
        QVERIFY(!source.isRunning());
        QCOMPARE(server.readCommand().value("cmd").toString(), QString("hello"));
        QCOMPARE(server.readCommand().value("cmd").toString(), QString("sign_out"));
        QCOMPARE(server.readCommand().value("cmd").toString(), QString("shutdown"));
        QCOMPARE(server.readLine(), QByteArray());
        QVERIFY(server.ended());
        QCOMPARE(errors.size(), 0);
    }

    // tests/standin_server.py, which the tests put their stand-in sidecars behind, listens however
    // long the library folder's path is (a socket's address holds 107 bytes), and a last log line
    // without a newline doesn't swallow how the connection ended.
    void theStandInServerServesDeepFoldersToTheEnd() {
        QTemporaryDir dir;
        const QString deep = dir.filePath(QString("a-long-name-").repeated(10));
        QVERIFY(QDir().mkpath(deep));
        chitra::CatalogDb db(deep + "/catalog.db");
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 1 << 20);
        const QString script = dir.filePath("ends.sh");
        QVERIFY(write(script, "#!/bin/sh\nprintf 'Said last' >&2\nexit 0\n"));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        chitra::ICloudSource source(&db, &cache, dir.filePath("session"), standIn(script));
        QSignalSpy logs(&source, &chitra::ICloudSource::debugLogLine);
        QSignalSpy errors(&source, &chitra::ICloudSource::errorOccurred);
        source.start(false);
        QTRY_VERIFY_WITH_TIMEOUT(!source.isRunning(), 20000);
        QVERIFY2(logs.contains(QVariantList{QString("Said last")}), qPrintable(QDebug::toString(logs)));
        QCOMPARE(errors.size(), 0);
        QCOMPARE(source.authState(), QString("offline"));
    }

    // A server that closes the connection before its welcome (of another build, or on its way out)
    // has the app run `start` and connect again; the commands it waited with go out once, in order.
    void aConnectionClosedBeforeTheWelcomeIsTriedAgain() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 1 << 20);
        ServerSocket server(dir.path());
        QVERIFY(server.listening());
        const QString starter = countingStarter(dir, 0); // the test's server listens on
        chitra::ICloudSource source(&db, &cache, dir.filePath("session"), starter);
        QSignalSpy errors(&source, &chitra::ICloudSource::errorOccurred);
        source.start(true);
        QVERIFY(server.accept());
        QVERIFY(!server.readLine().isEmpty());
        server.hangUp();
        QVERIFY(server.accept());
        QVERIFY(!server.readLine().isEmpty());
        QCOMPARE(readFile(starter + ".runs"), QByteArray("start\n"));
        QVERIFY(server.send("welcome\n"));
        QCOMPARE(server.readCommand().value("cmd").toString(), QString("hello"));
        QCOMPARE(server.readCommand().value("cmd").toString(), QString("auth_resume"));
        QVERIFY(source.isRunning());
        QVERIFY(server.send("=0\n"));
        QTRY_VERIFY(!source.isRunning());
        QCOMPARE(server.readLine(), QByteArray());
        QVERIFY(server.ended());
        QCOMPARE(readFile(starter + ".runs"), QByteArray("start\n"));
        QCOMPARE(errors.size(), 0);
    }

    // v15 contract with a mocked sidecar: what `asset_link` sends and what its answer becomes,
    // and nothing is sent to a sidecar that doesn't say it has the command.
    void assetLinksFollowTheProtocol() {
        for (const bool offered : {true, false}) {
            QTemporaryDir dir;
            const QString fakeSync = dir.filePath("fake-sync");
            QVERIFY(write(fakeSync, QByteArray(
                "#!/usr/bin/env python3\n"
                "import json, sys\n"
                "def emit(**obj):\n"
                "    print(json.dumps(obj), flush=True)\n"
                "for line in sys.stdin:\n"
                "    msg = json.loads(line)\n"
                "    with open(sys.argv[0] + '.commands', 'a') as f:\n"
                "        f.write(line)\n"
                "    if msg['cmd'] == 'hello':\n"
                "        emit(event='hello', id=msg['id'], ok=True") + (offered ? ", asset_links=True" : "") + QByteArray(")\n"
                "        emit(event='auth_state', state='authenticated')\n"
                "    elif msg['cmd'] == 'asset_link':\n"
                "        answer = dict(event='asset_link', source_id='icloud', asset_id=msg['asset_id'], request_id=msg['request_id'])\n"
                "        if msg['asset_id'] == 'bad':\n"
                "            emit(error='record gone', **answer)\n"
                "        else:\n"
                "            emit(url='https://links.example/v?e=1', size=6000000000, expires=1798062180, **answer)\n"
                "    elif msg['cmd'] == 'shutdown':\n"
                "        break\n")));
            QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
            chitra::CatalogDb db(dir.filePath("catalog.db"));
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, dir.filePath("cache"), 1 << 20);
            chitra::ICloudSource source(&db, &cache, dir.filePath("session"), standIn(fakeSync));
            QSignalSpy links(&source, &chitra::ICloudSource::assetLink);
            source.start(false);
            QTRY_COMPARE(source.authState(), QString("authenticated")); // sent after hello
            const int request = source.requestLink("vid");
            QCOMPARE(request != 0, offered);
            if (offered) {
                const int second = source.requestLink("bad");
                QVERIFY(second != request);
                QTRY_COMPARE(links.size(), 2);
                QCOMPARE(links.at(0).at(0).toInt(), request);
                QCOMPARE(links.at(0).at(1).toJsonObject(),
                         (QJsonObject{{"url", "https://links.example/v?e=1"}, {"size", 6000000000LL}, {"expires", 1798062180}}));
                QCOMPARE(links.at(1).at(0).toInt(), second);
                QCOMPARE(links.at(1).at(1).toJsonObject(), (QJsonObject{{"error", "record gone"}}));
            }
            source.stop();
            QList<QJsonObject> sent;
            for (const QByteArray &line : readFile(fakeSync + ".commands").split('\n')) {
                const QJsonObject command = QJsonDocument::fromJson(line).object();
                if (command.value("cmd") == "asset_link")
                    sent << command;
            }
            QCOMPARE(sent.size(), offered ? 2 : 0);
            if (offered)
                QCOMPARE(sent.at(0), (QJsonObject{{"cmd", "asset_link"}, {"id", request}, {"request_id", request}, {"asset_id", "vid"}}));
        }
    }

    // F0.6 contract with a mocked sidecar: the UI says hello in Sync Protocol v2 with its
    // icloud.writes switch, and its write capabilities come only from the sidecar's
    // capabilities events: explicit true flags only, and all off on sign-out, after the
    // sidecar dies, and with a v1 sidecar that never sends them.
    void syncProtocolV2CapabilitiesComeFromTheSidecar() {
        const auto capsOf = [](const chitra::Backend &b) {
            QStringList on;
            if (b.canFavorite()) on << "favorite";
            if (b.canHide()) on << "hide";
            if (b.canDelete()) on << "delete";
            if (b.canUpload()) on << "upload";
            if (b.canAlbums()) on << "albums";
            return on;
        };
        const auto readCommands = [](const QString &path) {
            QList<QJsonObject> out;
            for (const QByteArray &line : readFile(path).split('\n')) {
                if (!line.trimmed().isEmpty())
                    out << QJsonDocument::fromJson(line).object();
            }
            return out;
        };

        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "KEYS = ['canFavorite', 'canHide', 'canDelete', 'canUpload', 'canAlbums']\n"
            "log_path = sys.argv[0] + '.commands'\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "resumes = 0\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    with open(log_path, 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'protocol': 2, 'ok': True})\n"
            "        emit(dict({'event': 'capabilities'}, **{k: False for k in KEYS}))\n"
            "    elif cmd == 'auth_resume':\n"
            "        resumes += 1\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "        # Malformed flags stay off, missing ones too, and unknown keys are ignored.\n"
            "        emit({'event': 'capabilities', 'canFavorite': True, 'canDelete': True,\n"
            "              'canHide': 'yes', 'canUpload': 1, 'canTeleport': True})\n"
            "        if resumes == 2:\n"
            "            sys.exit(3)\n"
            "    elif cmd == 'sign_out':\n"
            "        emit({'event': 'auth_state', 'state': 'needs_login', 'apple_id': '', 'hint': ''})\n"
            "        emit(dict({'event': 'capabilities'}, **{k: False for k in KEYS}))\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        FakeFilePicker picker;
        {
            chitra::Backend backend(opts, &picker);
            QSignalSpy changed(&backend, &chitra::Backend::capabilitiesChanged);
            QCOMPARE(capsOf(backend), QStringList());

            QTRY_COMPARE(capsOf(backend), QStringList({"favorite", "delete"}));
            QCOMPARE(backend.authState(), QString("authenticated"));
            QVERIFY(changed.count() >= 1);

            // The handshake names the current version and carries the switch.
            const QList<QJsonObject> sent = readCommands(fakeSync + ".commands");
            QVERIFY(!sent.isEmpty());
            QCOMPARE(sent.first().value("cmd").toString(), QString("hello"));
            QCOMPARE(sent.first().value("protocol").toInt(), 32);
            QCOMPARE(sent.first().value("icloud_writes"), QJsonValue(true));
            QCOMPARE(sent.first().value("record"), QJsonValue(false)); // diagnostics.record is off

            backend.signOut();
            QTRY_COMPARE(backend.authState(), QString("needs_login"));
            QTRY_COMPARE(capsOf(backend), QStringList());

            // Signed in again, then the sidecar dies while writes are on: the UI can't
            // offer a write nobody can perform.
            backend.retryAuth();
            QTRY_COMPARE(backend.authState(), QString("offline"));
            QCOMPARE(capsOf(backend), QStringList());
        }

        // With the switch off the hello says so; and that the server is to record what it does.
        QVERIFY(QFile::remove(fakeSync + ".commands"));
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = false\n[diagnostics]\nrecord = true\n"));
        {
            chitra::Backend backend(opts, &picker);
            QTRY_COMPARE(backend.authState(), QString("authenticated"));
            const QList<QJsonObject> sent = readCommands(fakeSync + ".commands");
            QVERIFY(!sent.isEmpty());
            QCOMPARE(sent.first().value("protocol").toInt(), 32);
            QCOMPARE(sent.first().value("icloud_writes"), QJsonValue(false));
            QCOMPARE(sent.first().value("record"), QJsonValue(true));
        }

        // A v1 sidecar answers hello without a version and never sends capabilities.
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    if msg.get('cmd') == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'protocol': 1, 'ok': True})\n"
            "    elif msg.get('cmd') == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif msg.get('cmd') == 'shutdown':\n"
            "        break\n")));
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        {
            chitra::Backend backend(opts, &picker);
            QTRY_COMPARE(backend.authState(), QString("authenticated"));
            QTest::qWait(100);
            QCOMPARE(capsOf(backend), QStringList());
        }
    }

    // The session is on disk, so a sidecar that stopped has to start again to delete it.
    void signOutReachesAStoppedSidecar_data() {
        QTest::addColumn<bool>("removeLibrary");
        QTest::addColumn<QString>("state");
        QTest::newRow("keep") << false << "needs_login";
        QTest::newRow("remove") << true << "clearing_library";
    }

    void signOutReachesAStoppedSidecar() {
        QFETCH(bool, removeLibrary);
        QFETCH(QString, state);
        QTemporaryDir dir;
        const QString fakeSync = dir.filePath("stopped-sync.py");
        QVERIFY(write(fakeSync, "#!/usr/bin/env python3\n"
                                "import sys\n"
                                "for line in sys.stdin:\n"
                                "    with open(sys.argv[0] + '.commands', 'a') as f:\n"
                                "        f.write(line)\n"));
        const auto sentCommands = [&] {
            QList<QJsonObject> sent;
            for (const QByteArray &line : readFile(fakeSync + ".commands").split('\n')) {
                if (!line.trimmed().isEmpty())
                    sent << QJsonDocument::fromJson(line).object();
            }
            return sent;
        };
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        backend.signOut(removeLibrary);
        QCOMPARE(backend.authState(), state);
        QTRY_COMPARE(sentCommands().size(), 2);
        const QList<QJsonObject> sent = sentCommands();
        QCOMPARE(sent.at(0).value("cmd").toString(), QString("hello"));
        QCOMPARE(sent.at(1).value("cmd").toString(), QString("sign_out"));
        QCOMPARE(sent.at(1).value("remove_library").toBool(), removeLibrary);
    }

    // Without chitra-sync nothing is deleted, so nothing may say that it was.
    void signOutWithoutASidecarClaimsNothing_data() {
        QTest::addColumn<bool>("removeLibrary");
        QTest::newRow("keep") << false;
        QTest::newRow("remove") << true;
    }

    void signOutWithoutASidecarClaimsNothing() {
        QFETCH(bool, removeLibrary);
        QTemporaryDir dir;
        chitra::Backend::Options opts = backendOptions(dir);
        opts.syncExecutable.clear();
        QVERIFY(QDir().mkpath(opts.dataDir));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo src;
            src.sourceId = "icloud";
            src.kind = "icloud";
            QVERIFY(db.upsertSource(src));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "photo";
            a.captureEpochMs = 1700000000000LL;
            a.localDay = 20231114;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a}));
        }
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.wholeLibraryCount(), 1);
        backend.signOut(removeLibrary);
        QCOMPARE(backend.authState(), QString("sidecar_missing"));
        QVERIFY2(backend.errorMessage().contains("Reinstall Chitra"), qPrintable(backend.errorMessage()));
        QCOMPARE(backend.noticeMessage(), QString());
    }

    // #410: Sign Out and Remove empties the folders in the sidecar, while a copied video, photo or a
    // pasted image may still be on its way into one. Those delete themselves.
    // Keeping the library deletes nothing.
    void removingTheLibraryTakesWhatIsStillBeingSaved_data() {
        QTest::addColumn<bool>("removeLibrary");
        QTest::addColumn<bool>("copyAfterwards");
        QTest::addColumn<bool>("photo");
        for (const bool photo : {false, true}) {
            const QByteArray kind = photo ? "photo" : "video";
            QTest::newRow("remove, " + kind) << true << false << photo;
            QTest::newRow("remove, copied before it began, " + kind) << true << true << photo;
            QTest::newRow("keep, " + kind) << false << false << photo;
        }
    }

    void removingTheLibraryTakesWhatIsStillBeingSaved() {
        QFETCH(bool, removeLibrary);
        QFETCH(bool, copyAfterwards);
        QFETCH(bool, photo);
        QTemporaryDir dir;
        chitra::Backend::Options opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(QDir().mkpath(dir.filePath("cache/video")));
        QVERIFY(write(dir.filePath("cache/video/clip.mov"), "video"));
        QVERIFY(QDir().mkpath(dir.filePath("cache/display")));
        QVERIFY(writeTestImage(dir.filePath("cache/display/clip.png"), Qt::blue, 32, 24));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo src;
            src.sourceId = "icloud";
            src.kind = "icloud";
            src.label = "iCloud Photos";
            QVERIFY(db.upsertSource(src));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "clip";
            a.filename = photo ? "IMG_0001.HEIC" : "IMG_0001.MOV";
            a.captureEpochMs = 1700000000000LL;
            a.localDay = 20231114;
            a.flags = photo ? chitra::FlagNone : chitra::FlagVideo;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a}));
            QVERIFY(photo ? db.recordCacheEntry("icloud|clip", chitra::CacheTier::Display, "display/clip.png", 5, 1)
                          : db.recordCacheEntry("icloud|clip", chitra::CacheTier::Video, "video/clip.mov", 5, 1));
        }
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys, time\n"
            "def emit(**event): print(json.dumps(event), flush=True)\n"
            "for line in sys.stdin:\n"
            "    cmd = json.loads(line).get('cmd')\n"
            "    if cmd == 'auth_resume':\n"
            "        emit(event='auth_state', state='authenticated')\n"
            "        emit(event='capabilities', canUpload=True)\n"
            "    elif cmd == 'sign_out':\n"
            "        time.sleep(0.3)\n" // what was being saved is done first
            "        emit(event='capabilities')\n"
            "        if json.loads(line).get('remove_library'): emit(event='library_cleared')\n"
            "        emit(event='auth_state', state='needs_login')\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        QThreadPool *pool = nullptr;
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_VERIFY(backend.canUpload());
        QTRY_COMPARE(backend.totalCount(), 1);
        const auto filesIn = [&](const QString &folder) {
            QStringList out;
            for (QDirIterator it(dir.filePath(folder), QDir::Files, QDirIterator::Subdirectories); it.hasNext();)
                out << it.next();
            return out;
        };

        // Without a sign-out, the copy stays.
        backend.copyAssetToClipboard(0);
        QTRY_COMPARE(backend.noticeMessage(), QString(photo ? "Copied photo to clipboard" : "Copied video to clipboard"));
        QCOMPARE(filesIn("cache/clipboard").size(), 1);
        QVERIFY(QDir(dir.filePath("cache/clipboard")).removeRecursively());

        QVERIFY(pool->waitForDone(10000));
        QSemaphore started, release;
        const auto unpark = qScopeGuard([&] {
            release.release(64);
            pool->waitForDone(10000); // they use the semaphores
        });
        const int workers = pool->maxThreadCount();
        for (int i = 0; i < workers; ++i)
            pool->start([&] { started.release(); release.tryAcquire(1, 20000); });
        QVERIFY(started.tryAcquire(workers, 10000));
        auto *clip = new QMimeData;
        clip->setData("image/png", "png");
        QGuiApplication::clipboard()->setMimeData(clip);
        backend.uploads()->paste();
        QCOMPARE(backend.uploads()->pastedCount(), 1); // the dialog warns about it already
        if (!copyAfterwards)
            backend.copyAssetToClipboard(0);
        backend.signOut(removeLibrary);
        if (copyAfterwards)
            backend.copyAssetToClipboard(0);
        else if (removeLibrary) { // done before the app hears from the sidecar again
            release.release(workers);
            QVERIFY(pool->waitForDone(10000));
        }
        QTRY_COMPARE(backend.authState(), QString("needs_login"));
        QTRY_VERIFY(!backend.canUpload());
        release.release(workers);
        QTRY_COMPARE(backend.uploads()->pastedCount(), 0); // saved, and its answer is in
        QVERIFY(pool->waitForDone(10000));
        QCOMPARE(filesIn("cache/clipboard").size(), removeLibrary ? 0 : 1);
        QCoreApplication::processEvents(); // a copy given up on leaves the clipboard as it was
        QCOMPARE(QGuiApplication::clipboard()->mimeData()->data("image/png") == "png", removeLibrary);
        QCOMPARE(filesIn("data/pasted").size(), removeLibrary ? 0 : 1);
    }

    // The sidecar drops its queue on sign-out, so whatever waited for it must say so
    // instead of loading forever.
    void signOutFailsWhatWasStillDownloading() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo src;
            src.sourceId = "icloud";
            src.kind = "icloud";
            src.label = "iCloud Photos";
            QVERIFY(db.upsertSource(src));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "clip";
            a.filename = "IMG_0001.MOV";
            a.captureEpochMs = 1700000000000LL;
            a.localDay = 20231114;
            a.flags = chitra::FlagVideo;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a}));
        }
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "for line in sys.stdin:\n"
            "    cmd = json.loads(line).get('cmd')\n"
            "    if cmd == 'auth_resume':\n"
            "        print(json.dumps({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com'}), flush=True)\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        QTRY_VERIFY(backend.viewerMediaLoading());

        backend.signOut();
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaError().contains("interrupted"));
        QCOMPARE(backend.totalCount(), 1);
    }

    void offlineSessionResumesOnFocusAndRefresh_data() {
        QTest::addColumn<bool>("sidecarStops");
        QTest::newRow("sidecar running") << false;
        QTest::newRow("sidecar stopped") << true;
    }

    // Started without a network: coming back to the window or pressing R reconnects, once
    // each, and nothing asks in between.
    void offlineSessionResumesOnFocusAndRefresh() {
        QFETCH(bool, sidecarStops);
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString fakeSync = dir.filePath("fake-sync");
        const QString logPath = fakeSync + ".commands";
        // Offline for the first two attempts; the third is slow and answers after the next command.
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "log = sys.argv[0] + '.commands'\n"
            "def auth(state):\n"
            "    print(json.dumps({'event': 'auth_state', 'state': state, 'apple_id': 'test@example.com'}), flush=True)\n"
            "waiting = False\n"
            "for line in sys.stdin:\n"
            "    cmd = json.loads(line)['cmd']\n"
            "    with open(log, 'a') as f:\n"
            "        f.write(cmd + '\\n')\n"
            "    if cmd == 'auth_resume':\n"
            "        waiting = open(log).read().count('auth_resume') == 3\n"
            "        if not waiting:\n"
            "            auth('offline')\n"
            "            if os.path.exists(sys.argv[0] + '.stops'):\n"
            "                break\n"
            "    elif cmd == 'sync_start' and waiting:\n"
            "        waiting = False\n"
            "        auth('authenticated')\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        if (sidecarStops)
            QVERIFY(write(fakeSync + ".stops", "1"));
        const auto sent = [&logPath](const QByteArray &command) {
            return int(readFile(logPath).split('\n').count(command));
        };
        // Offline again, and the sidecar process gone if this row stops it.
        const auto settledOffline = [&](chitra::Backend &backend, int hellos) {
            QTRY_COMPARE(backend.authState(), QString("offline"));
            if (sidecarStops)
                QTRY_COMPARE(sent("hello"), hellos);
            QTest::qWait(200);
        };

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(sent("auth_resume"), 1);
        settledOffline(backend, 1);
        QCOMPARE(sent("auth_resume"), 1); // no polling

        backend.onWindowActivated();
        QTRY_COMPARE(sent("auth_resume"), 2);
        settledOffline(backend, 2);
        for (int i = 0; i < 5; ++i)
            backend.onWindowActivated();
        settledOffline(backend, 2);
        QCOMPARE(sent("auth_resume"), 2);

        backend.refreshNow();
        QCOMPARE(backend.authState(), QString("resuming"));
        QTRY_COMPARE(sent("auth_resume"), 3);
        backend.refreshNow(); // still connecting: doesn't start over
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QCOMPARE(sent("auth_resume"), 3);
        QTRY_VERIFY(sent("sync_start") >= 2); // the reconnected library syncs
        QCOMPARE(sent("hello"), sidecarStops ? 3 : 1);
    }

    // Pause Sync with a mocked sidecar: a paused library never asks for a catalog sync
    // (sign-in, focus, R), pausing stops the running one, resuming starts one, and the
    // pause survives a restart.
    // Sync protocol v10: what the sidecar holds, what the banner shows, and what Apply sends.
    void heldDeletionsAreAskedAboutUntilDecided() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString sidecar = dir.filePath("deletions.py");
        QVERIFY(QFile::copy(sourcePath("tests/deletions_sidecar.py"), sidecar));
        QVERIFY(QFile::setPermissions(sidecar, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const QString dbPath = dir.filePath("data/catalog.db");
        {
            chitra::CatalogDb schema(dbPath);
            QVERIFY(schema.open());
        }
        QVERIFY(execSql(dbPath,
            "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos');"
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < 30) "
            "INSERT INTO assets (source_id, asset_id, capture_epoch_ms, local_day) "
            "SELECT 'icloud', printf('p%02d', i), 1600000000000 + i * 86400000, 20200901 + i % 3 FROM n;"
            "INSERT INTO pending_deletions (source_id, asset_id, held) "
            "SELECT source_id, asset_id, asset_id < 'p05' FROM assets WHERE asset_id < 'p08';"));
        const auto commands = [&](const QString &name) {
            QList<QJsonObject> out;
            for (const QByteArray &line : readFile(dir.filePath("deletions.commands")).split('\n')) {
                const QJsonObject obj = QJsonDocument::fromJson(line).object();
                if (obj.value("cmd").toString() == name)
                    out << obj;
            }
            return out;
        };
        const auto syncReports = [&](const QByteArray &events) { return write(dir.filePath("deletions.events"), events); };
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(sidecar);
        FakeFilePicker picker;
        {
            chitra::Backend backend(opts, &picker);
            QTRY_COMPARE(backend.heldDeletions(), 5);
            QCOMPARE(backend.totalCount(), 30);
            QCOMPARE(commands("hello").constFirst().value("protocol").toInt(), 32);
            backend.setView("deletions");
            QTRY_COMPARE(backend.totalCount(), 5); // not the ones a sync is still counting
            QTRY_COMPARE(backend.allCount(), 30); // the sidebar still counts the library
            // Review follows the set while it is open.
            QTRY_COMPARE(backend.authState(), QString("authenticated"));
            QVERIFY(execSql(dbPath, "UPDATE pending_deletions SET held = 1 WHERE asset_id = 'p05'"));
            QVERIFY(syncReports(R"([{"count": 6, "notify": true}])"));
            backend.refreshNow();
            QTRY_COMPARE(backend.totalCount(), 6);
            QVERIFY(execSql(dbPath, "UPDATE pending_deletions SET held = 0 WHERE asset_id = 'p05'"));
            QVERIFY(syncReports(R"([{"count": 5, "notify": false}])"));
            backend.refreshNow();
            QTRY_COMPARE(backend.totalCount(), 5);
            backend.ignoreHeldDeletions();
            QCOMPARE(backend.heldDeletions(), 0);
            QCOMPARE(backend.activeView(), QString("all"));
            QVERIFY(backend.canGoBack());
            backend.goBack(); // not into a review without its question
            QCOMPARE(backend.activeView(), QString("all"));
            backend.applyHeldDeletions(); // nothing is being asked
            // A photo iCloud brought back leaves the set quietly; a new deletion asks again.
            QVERIFY(syncReports(R"([{"count": 4, "notify": false}])"));
            QSignalSpy changed(&backend, &chitra::Backend::heldDeletionsChanged);
            backend.refreshNow();
            QTRY_VERIFY(!QFile::exists(dir.filePath("deletions.events"))); // reported
            QVERIFY(syncReports(R"([{"count": 6, "notify": true}])"));
            backend.refreshNow();
            QTRY_COMPARE(backend.heldDeletions(), 6);
            QCOMPARE(changed.count(), 1);
            // The sidecar holds five by now: it changes nothing and says so.
            backend.applyHeldDeletions();
            QTRY_COMPARE(backend.heldDeletions(), 5);
            QCOMPARE(commands("deletions_apply").constLast().value("revision").toInt(), 106);
            QCOMPARE(backend.totalCount(), 30);
            backend.ignoreHeldDeletions();
        }
        // "For now": the next start asks again.
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.heldDeletions(), 5);
        backend.applyHeldDeletions();
        QTRY_COMPARE(backend.heldDeletions(), 0);
        QTRY_COMPARE(backend.totalCount(), 25);
        QCOMPARE(commands("deletions_apply").size(), 2);
    }

    // Apply takes every held deletion, so Review shows them all, whichever library the user
    // looks at. The choice itself and the sidebar's counts stay as they are.
    void heldDeletionsReviewCoversBothLibraries() {
        QTemporaryDir dir;
        chitra::Backend::Options opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("p", QDate(2026, 11, 30), 5, 2) + syncRows("s", QDate(2026, 11, 29), 4, 1)));
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 's-%';"
            "INSERT INTO pending_deletions (source_id, asset_id, held) SELECT source_id, asset_id, 1 FROM assets "
            "WHERE asset_id IN ('p-0000-000', 'p-0001-001', 's-0001-000');"));
        const QString sidecar = dir.filePath("deletions.py");
        QVERIFY(QFile::copy(sourcePath("tests/deletions_sidecar.py"), sidecar));
        QVERIFY(QFile::setPermissions(sidecar, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(sidecar);
        chitra::Backend backend(opts);
        const auto ids = [&] {
            QStringList out;
            for (int i = 0; i < backend.totalCount(); ++i)
                out << backend.rowModel()->assetAt(i).value("assetId").toString();
            out.sort();
            return out;
        };
        const QStringList held{"p-0000-000", "p-0001-001", "s-0001-000"};
        QTRY_COMPARE(backend.heldDeletions(), 3);
        QTRY_VERIFY(backend.hasSharedLibrary());

        const QHash<QString, int> size{{"both", 14}, {"personal", 10}, {"shared", 4}};
        for (const QString library : {"personal", "shared", "both"}) {
            backend.setLibrary(library);
            QTRY_COMPARE(backend.totalCount(), size[library]);
            backend.setView("deletions");
            QTRY_COMPARE(ids(), held);
            QTRY_COMPARE(backend.allCount(), size[library]);
            QCOMPARE(backend.wholeLibraryCount(), 14);
            QCOMPARE(backend.library(), library);
            backend.setView("all");
            QTRY_COMPARE(backend.totalCount(), size[library]);
            QCOMPARE(backend.library(), library);
        }

        // Switching while Review is open changes the counts beside it, not what it shows.
        backend.setView("deletions");
        QTRY_COMPARE(ids(), held);
        backend.cycleLibrary(false);
        QCOMPARE(backend.library(), QString("personal"));
        QTRY_COMPARE(backend.allCount(), 10);
        QCOMPARE(ids(), held);
        backend.applyHeldDeletions();
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(backend.library(), QString("personal"));
        QTRY_COMPARE(backend.totalCount(), 8);
        QTRY_COMPARE(backend.wholeLibraryCount(), 11);
    }

    void pauseSyncStopsCatalogSyncAndSurvivesRestart() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString fakeSync = dir.filePath("fake-sync");
        const QString logPath = fakeSync + ".commands";
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    with open(sys.argv[0] + '.commands', 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'protocol': 3, 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto commands = [&logPath](const QString &name) {
            QList<QJsonObject> out;
            for (const QByteArray &line : readFile(logPath).split('\n')) {
                const QJsonObject obj = QJsonDocument::fromJson(line).object();
                if (obj.value("cmd").toString() == name)
                    out << obj;
            }
            return out;
        };
        // Commands reach the sidecar in order: once a second auth_resume is logged, any
        // sync_start sent for sign-in, focus or R before it is logged too.
        const auto expectNoSyncAfterFocusAndRefresh = [&](chitra::Backend &backend) {
            QTRY_COMPARE(backend.authState(), QString("authenticated"));
            backend.onWindowActivated();
            QVERIFY(backend.noticeMessage().isEmpty()); // Only an explicit refresh explains itself.
            backend.refreshNow();
            QVERIFY(backend.noticeMessage().contains("Shift+R"));
            backend.retryAuth();
            QTRY_COMPARE(commands("auth_resume").size(), 2);
            QCOMPARE(commands("sync_start").size(), 0);
        };
        const QString settingsPath = dir.filePath("data/settings.ini");

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;

        // Not paused: signing in starts an incremental sync, as before.
        {
            chitra::Backend backend(opts, &picker);
            QVERIFY(!backend.syncPaused());
            QTRY_COMPARE(commands("sync_start").size(), 1);
            QCOMPARE(commands("sync_start").first().value("mode").toString(), QString("incremental"));
            QCOMPARE(commands("hello").size(), 1);
            QCOMPARE(commands("hello").first().value("sync_paused"), QJsonValue(false));

            QSignalSpy changed(&backend, &chitra::Backend::syncChanged);
            backend.toggleSyncPaused();
            QVERIFY(backend.syncPaused());
            QCOMPARE(changed.count(), 1);
            QTRY_COMPARE(commands("sync_stop").size(), 1);
            QTRY_COMPARE(QSettings(settingsPath, QSettings::IniFormat).value("icloud/sync_paused").toBool(), true);
        }

        // Paused across a restart: the sidecar hears of it, and nothing asks it for a catalog sync.
        QVERIFY(QFile::remove(logPath));
        {
            chitra::Backend backend(opts, &picker);
            QVERIFY(backend.syncPaused());
            expectNoSyncAfterFocusAndRefresh(backend);
            QCOMPARE(commands("sync_stop").size(), 0); // nothing was running to stop
            QCOMPARE(commands("hello").size(), 1);
            QCOMPARE(commands("hello").first().value("sync_paused"), QJsonValue(true));

            // Resuming asks for an incremental sync, which continues an interrupted crawl.
            backend.setSyncPaused(false);
            QVERIFY(!backend.syncPaused());
            QTRY_COMPARE(commands("sync_start").size(), 1);
            QCOMPARE(commands("sync_start").first().value("mode").toString(), QString("incremental"));
            QTRY_COMPARE(QSettings(settingsPath, QSettings::IniFormat).value("icloud/sync_paused").toBool(), false);
        }
    }

    // #620: the sidecar learns whether to go on after the window closes, and an app that comes back
    // to a running sync shows it at once.
    void workAfterCloseIsToldAndARunningSyncShown() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString fakeSync = dir.filePath("fake-sync");
        const QString logPath = fakeSync + ".commands", configPath = dir.filePath("config.toml");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "auth = {'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''}\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    with open(sys.argv[0] + '.commands', 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    answers = {'hello': [{'event': 'hello', 'id': msg.get('id'), 'ok': True},\n"
            "                         {'event': 'sync_progress', 'zone': 'PrimarySync', 'synced': 20, 'total': 80, 'phase': 'crawl'},\n"
            "                         {'event': 'background_progress', 'phase': 'details', 'done': 3, 'total': 9}],\n"
            "               'auth_resume': [auth]}\n"
            "    for answer in answers.get(msg['cmd'], []):\n"
            "        print(json.dumps(answer), flush=True)\n"
            "    if msg['cmd'] == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto told = [&logPath](const QString &name, const QString &field) {
            QJsonArray values;
            for (const QByteArray &line : readFile(logPath).split('\n')) {
                const QJsonObject obj = QJsonDocument::fromJson(line).object();
                if (obj.value("cmd").toString() == name)
                    values << obj.value(field);
            }
            return values;
        };
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        opts.configPath = configPath;
        FakeFilePicker picker;
        {
            chitra::Backend backend(opts, &picker);
            QTRY_COMPARE(told("sync_start", "mode"), QJsonArray{"incremental"});
            QCOMPARE(told("hello", "work_after_close"), QJsonArray{true}); // the default
            QCOMPARE(backend.syncPhase(), QString("crawl"));
            QCOMPARE(backend.syncSynced(), 20);
            QCOMPARE(backend.syncTotal(), 80);
            QCOMPARE(backend.backgroundPhase(), QString("details"));

            backend.setSetting("icloud.work_after_close", false);
        } // closed before the setting can have been saved and read again
        QCOMPARE(told("work_after_close", "on"), QJsonArray{false});
        QCOMPARE(told("shutdown", "id").size(), 1);
        QVERIFY(readFile(configPath).contains("work_after_close = false"));
        QVERIFY(QFile::remove(logPath));
        {
            chitra::Backend backend(opts, &picker);
            QTRY_COMPARE(told("hello", "work_after_close"), QJsonArray{false});
        }
        QVERIFY(QFile::remove(logPath));
        {
            qputenv("CHITRA_WORK_AFTER_CLOSE", "1");
            const auto unset = qScopeGuard([] { qunsetenv("CHITRA_WORK_AFTER_CLOSE"); });
            chitra::Backend backend(opts, &picker);
            QTRY_COMPARE(told("hello", "work_after_close"), QJsonArray{true});
        }
        // With CHITRA_OFFLINE there is no sidecar at all, so nothing can outlive the window.
        QVERIFY(QFile::remove(logPath));
        {
            const QByteArray saved = qgetenv("CHITRA_OFFLINE");
            qputenv("CHITRA_OFFLINE", "1");
            opts.autoStartICloud = chitra::Backend::defaultOptions().autoStartICloud;
            saved.isNull() ? qunsetenv("CHITRA_OFFLINE") : qputenv("CHITRA_OFFLINE", saved);
            chitra::Backend backend(opts, &picker);
            backend.onWindowActivated();
            QCOMPARE(backend.authState(), QString("offline")); // "resuming" once it starts one
        }
        QVERIFY(!QFile::exists(logPath));
    }

    // #269: while paused, focus and R open the libraries a failed discovery left closed, so
    // canAlbums turns on without a catalog sync; once it is on they send nothing.
    void pausedFocusOpensTheLibrariesButNeverSyncs() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString fakeSync = dir.filePath("fake-sync");
        const QString logPath = fakeSync + ".commands";
        // The first libraries_open finds iCloud still unreachable; the next one opens them.
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "KEYS = ['canFavorite', 'canHide', 'canDelete', 'canUpload', 'canAlbums']\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "def caps():\n"
            "    emit({'event': 'capabilities', 'canFavorite': True, 'canHide': False, 'canDelete': True,\n"
            "          'canUpload': True, 'canAlbums': opens >= 2})\n"
            "opens = 0\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    with open(sys.argv[0] + '.commands', 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'protocol': 9, 'ok': True})\n"
            "        emit(dict({'event': 'capabilities'}, **{k: False for k in KEYS}))\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "        caps()\n"
            "    elif cmd == 'libraries_open':\n"
            "        opens += 1\n"
            "        if opens >= 2:\n"
            "            caps()\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto commands = [&logPath](const QString &name) {
            QList<QJsonObject> out;
            for (const QByteArray &line : readFile(logPath).split('\n')) {
                const QJsonObject obj = QJsonDocument::fromJson(line).object();
                if (obj.value("cmd").toString() == name)
                    out << obj;
            }
            return out;
        };
        // Commands reach the sidecar in order: once this auth_resume is logged, everything
        // sent before it is logged too. Then wait out "resuming", or the next step sends nothing.
        int resumes = 1;
        const auto sent = [&](chitra::Backend &backend, const QString &name) {
            backend.retryAuth();
            ++resumes;
            [&] { QTRY_COMPARE(commands("auth_resume").size(), resumes); }();
            [&] { QTRY_COMPARE(backend.authState(), QString("authenticated")); }();
            return commands(name).size();
        };

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        QSettings(dir.filePath("data/settings.ini"), QSettings::IniFormat).setValue("icloud/sync_paused", true);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        FakeFilePicker picker;
        {
            chitra::Backend backend(opts, &picker);
            QVERIFY(backend.syncPaused());
            QTRY_COMPARE(backend.authState(), QString("authenticated"));
            QTRY_VERIFY(backend.canUpload());
            QCOMPARE(sent(backend, "libraries_open"), 0); // signing in opens them by itself

            backend.onWindowActivated(); // still offline: albums stay off
            QCOMPARE(sent(backend, "libraries_open"), 1);
            QVERIFY(!backend.canAlbums());

            backend.refreshNow(); // back online, R opens them
            QTRY_VERIFY(backend.canAlbums());
            QCOMPARE(commands("libraries_open").size(), 2);

            backend.refreshNow(); // open: nothing more to ask for
            QCOMPARE(sent(backend, "libraries_open"), 2);
            QCOMPARE(commands("sync_start").size(), 0);
            QVERIFY(backend.syncPaused());

            backend.setSyncPaused(false); // resuming syncs, as before
            QTRY_COMPARE(commands("sync_start").size(), 1);
            QCOMPARE(commands("libraries_open").size(), 2);
        }

        // With writes off, open libraries can't turn anything on: paused focus sends nothing.
        QVERIFY(QFile::remove(logPath));
        QSettings(dir.filePath("data/settings.ini"), QSettings::IniFormat).setValue("icloud/sync_paused", true);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = false\n"));
        {
            chitra::Backend backend(opts, &picker);
            QTRY_COMPARE(backend.authState(), QString("authenticated"));
            resumes = 1;
            backend.onWindowActivated();
            backend.refreshNow();
            QCOMPARE(sent(backend, "libraries_open"), 0);
            QCOMPARE(commands("sync_start").size(), 0);
        }
    }

    // Q28: Recently Added holds library photos added since the start of the day 30 days ago
    // (in capture order); Edited holds those with adjustments. Hidden, deleted and Shared
    // Album photos stay out of both.
    // What a drop or Import hands to the sidecar (Q29): photos and videos only, the others
    // named; folders with their subfolders, hidden entries left out; and the capture time and
    // size the placeholder shows, from the file's EXIF.
    void uploadScanReadsCaptureTimeAndSkipsOtherFiles() {
        QTemporaryDir dir;
        const QString root = dir.filePath("Trip");
        QVERIFY(QDir().mkpath(root + "/day 2"));
        QVERIFY(QDir().mkpath(root + "/.thumbnails"));
        TiffWriter w{true};
        const QByteArray exif = w.build({}, {w.ascii(0x9003, "2025:09:12 14:30:05"), w.ascii(0x9011, "+02:00")});
        QVERIFY(write(root + "/IMG_1.JPG", jpegWithApp1(tinyJpeg(), exif)));
        QVERIFY(write(root + "/day 2/IMG_2.jpg", tinyJpeg()));
        QVERIFY(write(root + "/day 2/clip.MOV", "not really a video"));
        QVERIFY(write(root + "/notes.txt", "hello"));
        QVERIFY(write(root + "/anim.gif", "GIF89a")); // iCloud refuses GIF and TIFF with 415 (#235)
        QVERIFY(write(root + "/scan.TIFF", "II*"));
        QVERIFY(write(root + "/.thumbnails/t.jpg", tinyJpeg()));
        QVERIFY(write(root + "/.hidden.jpg", tinyJpeg()));

        const chitra::uploads::Scan scan = chitra::uploads::scan({root, root + "/IMG_1.JPG"});
        QCOMPARE(scan.folderName, QString("Trip"));
        QStringList names;
        for (const auto &f : scan.files)
            names << QDir(root).relativeFilePath(f.path);
        QCOMPARE(names, QStringList({"IMG_1.JPG", "day 2/IMG_2.jpg", "day 2/clip.MOV"})); // each once
        QCOMPARE(scan.skipped, QStringList({"anim.gif", "notes.txt", "scan.TIFF"}));

        const chitra::uploads::File &shot = scan.files.at(0);
        QCOMPARE(shot.captureMs, QDateTime(QDate(2025, 9, 12), QTime(12, 30, 5), QTimeZone::UTC).toMSecsSinceEpoch());
        QCOMPARE(shot.tzOffsetSec, 7200);
        QCOMPARE(QSize(shot.width, shot.height), QSize(16, 12));
        // Without EXIF, the file's own date, as iCloud would use.
        const QFileInfo plain(root + "/day 2/IMG_2.jpg");
        QCOMPARE(scan.files.at(1).captureMs, plain.lastModified().toMSecsSinceEpoch());
    }

    // The ways in end-to-end against a sidecar keeping its queue with chitra-sync's own
    // SyncDatabase: a batch shows at once as placeholders and waits out its Undo window;
    // the next batch closes it; Undo takes a batch back before anything is sent; a folder
    // asks first; a failure waits for Retry; and with writes off nothing is sent.
    void uploadsShowAtOnceWaitForUndoAndRetryFailures() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        const QString files = dir.filePath("files");
        QVERIFY(QDir().mkpath(files + "/Album") && QDir().mkpath(files + "/Later"));
        for (const char *name : {"a.jpg", "b.jpg", "c.jpg", "notes.txt", "Album/d.jpg", "Later/e.jpg"})
            QVERIFY(write(files + "/" + name, QString(name).endsWith(".txt") ? QByteArray("x") : tinyJpeg()));
        const auto commands = [&](const QString &cmd) {
            QList<QJsonObject> out;
            for (const QByteArray &line : readFile(script.left(script.size() - 3) + ".commands").split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("cmd").toString() == cmd)
                    out << o;
            }
            return out;
        };
        const auto shownIds = [](chitra::Backend &b) {
            QStringList ids;
            for (int i = 0; i < b.totalCount(); ++i)
                ids << b.rowModel()->assetAt(i).value("assetId").toString();
            ids.sort();
            return ids;
        };

        chitra::Backend backend(opts, new FakeFilePicker);
        chitra::UploadController *uploads = backend.uploads();
        QTRY_VERIFY(backend.canUpload());

        const auto indexOf = [&](const QString &assetId) {
            for (int i = 0; i < backend.totalCount(); ++i) {
                if (backend.rowModel()->assetAt(i).value("assetId").toString() == assetId)
                    return i;
            }
            return -1;
        };

        // A batch: its placeholder shows straight away, nothing is released, and the file
        // that isn't a photo is named.
        uploads->addPaths({files + "/a.jpg", files + "/notes.txt"});
        QTRY_VERIFY(!uploads->undoText().isEmpty());
        QTRY_COMPARE(shownIds(backend).size(), 1);
        QVERIFY(shownIds(backend).first().startsWith('u'));
        QCOMPARE(backend.rowModel()->assetAt(0).value("sourceId").toString(), QString("upload"));
        QVERIFY2(backend.noticeMessage().contains("notes.txt"), qPrintable(backend.noticeMessage()));
        QCOMPARE(commands("upload").size(), 1);
        QCOMPARE(commands("upload").first().value("hold").toBool(), true);
        QCOMPARE(commands("upload").first().value("files").toArray().size(), 1);
        QVERIFY(commands("upload_release").isEmpty());
        QCOMPARE(uploads->pendingCount(), 1);

        // The next batch closes the first one's window: a.jpg goes to iCloud and replaces its
        // placeholder. Undo then takes back only the newest batch, which is never sent.
        uploads->addPaths({files + "/b.jpg"});
        QTRY_COMPARE(commands("upload_release").size(), 1);
        QTRY_VERIFY(shownIds(backend).contains("A_a"));
        // a.jpg's window may also have closed on its own, before b.jpg is queued (its scan
        // waits its turn on a busy thread pool), so wait for b.jpg's window to open.
        QTRY_VERIFY(!uploads->undoText().isEmpty());
        QVERIFY(uploads->undo());
        QVERIFY(uploads->undoText().isEmpty());
        QTRY_COMPARE(shownIds(backend), QStringList({"A_a"}));
        QCOMPARE(commands("upload_discard").size(), 1);
        QCOMPARE(commands("upload_release").size(), 1);
        QVERIFY(!uploads->undo());
        QTRY_COMPARE(uploads->pendingCount(), 0);
        QVERIFY(QFile::exists(files + "/b.jpg")); // Undo never touches the file

        // A folder asks first and, once confirmed, goes without an Undo window. It fails
        // here and waits, badge and all, for Retry.
        QVERIFY(write(script.left(script.size() - 3) + ".mode", "fail"));
        uploads->addPaths({files + "/Album"});
        QTRY_VERIFY(uploads->confirmText().contains("Album"));
        QCOMPARE(commands("upload").size(), 2);
        uploads->confirm(true);
        QTRY_COMPARE(uploads->failedCount(), 1);
        QVERIFY(uploads->undoText().isEmpty());
        QCOMPARE(commands("upload").last().value("hold").toBool(), false);
        const QVariantMap failed = uploads->failed().first().toMap();
        QCOMPARE(failed.value("name").toString(), QString("d.jpg"));
        const QString placeholder = "u" + failed.value("uploadId").toString();
        QCOMPARE(uploads->tileStates().value(placeholder).toString(), QString("failed"));
        QTRY_VERIFY(shownIds(backend).contains(placeholder));
        // Focused and selected, the placeholder stays so as the photo that replaces it, even
        // though that photo lands elsewhere in the grid (older than A_a, unlike the placeholder).
        QCOMPARE(indexOf(placeholder), 0);
        backend.setFocusedIndex(0);
        backend.toggleSelected(0);
        QVERIFY(QFile::remove(script.left(script.size() - 3) + ".mode"));
        uploads->retry({});
        QTRY_VERIFY(shownIds(backend).contains("A_d"));
        QTRY_COMPARE(uploads->failedCount(), 0);
        QVERIFY(!shownIds(backend).contains(placeholder));
        QTRY_COMPARE(backend.focusedIndex(), indexOf("A_d"));
        QCOMPARE(indexOf("A_d"), 1);
        QCOMPARE(backend.selectedCount(), 1);
        QVERIFY(backend.isSelected(1));
        backend.clearSelection();

        // Picked as a placeholder, it still is as the photo: Ctrl+click takes it along (#671).
        QVERIFY(write(script.left(script.size() - 3) + ".mode", "fail"));
        uploads->addPaths({files + "/Later"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_COMPARE(uploads->failedCount(), 1);
        QTRY_COMPARE(backend.totalCount(), 3);
        backend.pickIndex(0);
        QVERIFY(QFile::remove(script.left(script.size() - 3) + ".mode"));
        uploads->retry({});
        QTRY_VERIFY(shownIds(backend).contains("A_e"));
        QTRY_COMPARE(backend.focusedIndex(), indexOf("A_e"));
        backend.toggleSelectedWithCurrent(indexOf("A_a"));
        QCOMPARE(backend.selectedCount(), 2);
        backend.clearSelection();

        // Cancelling the question sends nothing.
        uploads->addPaths({files + "/Album"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(false);
        QVERIFY(uploads->confirmText().isEmpty());
        QCOMPARE(commands("upload").size(), 4);

        // More than 50 loose files ask too; 50 don't.
        QStringList many;
        for (int i = 0; i < 51; ++i) {
            many << files + QStringLiteral("/many-%1.jpg").arg(i);
            QVERIFY(write(many.last(), tinyJpeg()));
        }
        uploads->addPaths(many);
        QTRY_COMPARE(uploads->confirmText(), QString("Add 51 files to iCloud?"));
        uploads->confirm(false);
        uploads->addPaths(many.mid(0, 50));
        QTRY_COMPARE(commands("upload").size(), 5);
        QVERIFY(uploads->confirmText().isEmpty());
        QCOMPARE(commands("upload").last().value("files").toArray().size(), 50);
        // The sidecar logs the command before it answers, and Undo starts with the answer.
        QTRY_VERIFY(!uploads->undoText().isEmpty());
        QVERIFY(uploads->undo());

        // A video still waiting to upload plays from the file itself.
        QVERIFY(write(files + "/clip.mov", "synthetic movie"));
        uploads->addPaths({files + "/clip.mov"});
        int clip = -1;
        QTRY_VERIFY([&] {
            for (int i = 0; i < backend.totalCount(); ++i) {
                if (backend.rowModel()->assetAt(i).value("filename").toString() == "clip.mov")
                    return (clip = i) >= 0;
            }
            return false;
        }());
        QTRY_VERIFY(!uploads->undoText().isEmpty()); // the answer, which ties the tile to its file
        backend.openViewer(clip);
        QTRY_COMPARE(backend.viewerMediaUrl(), QUrl::fromLocalFile(files + "/clip.mov").toString());
    }

    // Regression for #795: if a catalog reload finishes after the sidecar swaps the placeholder
    // row for the uploaded asset in SQLite, but before upload_state "done" arrives over the
    // socket, focus (including pick state), selection and an open viewer must still follow the
    // uploaded photo once "done" lands — without overriding a focus move the user made meanwhile.
    void uploadFollowSurvivesReloadBeforeUploadDone() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        const QString files = dir.filePath("files");
        QVERIFY(QDir().mkpath(files + "/Seed") && QDir().mkpath(files + "/Pick")
                && QDir().mkpath(files + "/Select") && QDir().mkpath(files + "/Move")
                && QDir().mkpath(files + "/Viewer") && QDir().mkpath(files + "/Chain1")
                && QDir().mkpath(files + "/Chain2") && QDir().mkpath(files + "/Excl")
                && QDir().mkpath(files + "/Manual"));
        for (const char *name : {"Seed/a.jpg", "Seed/b.jpg", "Pick/c.jpg", "Select/d.jpg",
                                 "Move/e.jpg", "Viewer/f.jpg", "Chain1/g.jpg", "Chain2/h.jpg",
                                 "Excl/i.jpg", "Manual/j.jpg"})
            QVERIFY(write(files + "/" + name, tinyJpeg()));
        const QString modePath = script.left(script.size() - 3) + ".mode";

        chitra::Backend backend(opts, new FakeFilePicker);
        chitra::UploadController *uploads = backend.uploads();
        QTRY_VERIFY(backend.canUpload());

        const auto indexOf = [&](const QString &assetId) {
            for (int i = 0; i < backend.totalCount(); ++i) {
                if (backend.rowModel()->assetAt(i).value("assetId").toString() == assetId)
                    return i;
            }
            return -1;
        };

        // Seed A_a and A_b via a folder (no 5s Undo window) so placeholders land at index 0
        // while A_c..A_j land at later indices.
        uploads->addPaths({files + "/Seed"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_VERIFY(indexOf("A_a") == 0 && indexOf("A_b") == 1);

        // 1. Picked focus (and its pick state for Ctrl+click) follows A_c across reload-before-done.
        QVERIFY(write(modePath, "fail"));
        uploads->addPaths({files + "/Pick"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_COMPARE(uploads->failedCount(), 1);
        QTRY_COMPARE(backend.totalCount(), 3);
        backend.pickIndex(0);
        QVERIFY(write(modePath, "hold_done"));
        uploads->retry({});
        QTRY_COMPARE(indexOf("A_c"), 2);
        QVERIFY(QFile::remove(modePath));
        backend.refreshNow(); // flushes held upload_state done
        QTRY_COMPARE(uploads->failedCount(), 0);
        QTRY_COMPARE(backend.focusedIndex(), indexOf("A_c"));
        backend.toggleSelectedWithCurrent(indexOf("A_a"));
        QCOMPARE(backend.selectedCount(), 2);
        backend.clearSelection();

        // 2. Focus and selection both follow A_d across reload-before-done.
        QVERIFY(write(modePath, "fail"));
        uploads->addPaths({files + "/Select"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_COMPARE(uploads->failedCount(), 1);
        QTRY_COMPARE(backend.totalCount(), 4);
        backend.setFocusedIndex(0);
        backend.toggleSelected(0);
        QVERIFY(write(modePath, "hold_done"));
        uploads->retry({});
        QTRY_COMPARE(indexOf("A_d"), 3);
        QVERIFY(QFile::remove(modePath));
        backend.refreshNow();
        QTRY_COMPARE(uploads->failedCount(), 0);
        QTRY_COMPARE(backend.focusedIndex(), indexOf("A_d"));
        QCOMPARE(backend.selectedCount(), 1);
        QVERIFY(backend.isSelected(indexOf("A_d")));
        backend.clearSelection();

        // 3. If the user explicitly picks the fallback photo before upload_state done lands,
        // their choice wins (even though focus already fell back to A_a).
        QVERIFY(write(modePath, "fail"));
        uploads->addPaths({files + "/Move"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_COMPARE(uploads->failedCount(), 1);
        QTRY_COMPARE(backend.totalCount(), 5);
        backend.pickIndex(0);
        QVERIFY(write(modePath, "hold_done"));
        uploads->retry({});
        QTRY_COMPARE(indexOf("A_e"), 4);
        QCOMPARE(backend.focusedIndex(), indexOf("A_a"));
        backend.pickIndex(indexOf("A_a"));
        QVERIFY(QFile::remove(modePath));
        backend.refreshNow();
        QTRY_COMPARE(uploads->failedCount(), 0);
        QTRY_COMPARE(uploads->pendingCount(), 0);
        QCOMPARE(backend.focusedIndex(), indexOf("A_a"));

        // 4. An open viewer on the placeholder also follows A_f across reload-before-done.
        QVERIFY(write(modePath, "fail"));
        uploads->addPaths({files + "/Viewer"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_COMPARE(uploads->failedCount(), 1);
        QTRY_COMPARE(backend.totalCount(), 6);
        backend.openViewer(0);
        QVERIFY(backend.viewerOpen());
        QVERIFY(write(modePath, "hold_done"));
        uploads->retry({});
        QTRY_COMPARE(indexOf("A_f"), 5);
        QVERIFY(QFile::remove(modePath));
        backend.refreshNow();
        QTRY_COMPARE(uploads->failedCount(), 0);
        QTRY_COMPARE(backend.viewerAsset().value("assetId").toString(), QString("A_f"));
        QCOMPARE(backend.focusedIndex(), indexOf("A_f"));
        backend.closeViewer();

        // 5. Two successive automatic reloads before either upload_state done arrives keep the
        // original focused upload (h.jpg at index 0) instead of letting the fallback (g.jpg) hijack it.
        QVERIFY(write(modePath, "fail"));
        uploads->addPaths({files + "/Chain1"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_COMPARE(uploads->failedCount(), 1);
        uploads->addPaths({files + "/Chain2"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_COMPARE(uploads->failedCount(), 2);
        QTRY_COMPARE(backend.totalCount(), 8);
        // The two placeholders sit at indices 0 and 1; pick index 0 and retry it first so reload #1
        // falls back to the other placeholder at index 0, then retry the second while both stay held.
        const QString firstName = backend.rowModel()->assetAt(0).value("filename").toString();
        const QString secondName = backend.rowModel()->assetAt(1).value("filename").toString();
        QVERIFY((firstName == "g.jpg" && secondName == "h.jpg")
                || (firstName == "h.jpg" && secondName == "g.jpg"));
        const QString firstAssetId = QStringLiteral("A_") + firstName.left(1);
        const QString secondAssetId = QStringLiteral("A_") + secondName.left(1);
        QVariant firstUploadId;
        for (const QVariant &item : uploads->failed()) {
            const QVariantMap m = item.toMap();
            if (m.value("name").toString() == firstName)
                firstUploadId = m.value("uploadId");
        }
        QVERIFY(firstUploadId.isValid());
        backend.pickIndex(0);
        QVERIFY(write(modePath, "hold_done"));
        uploads->retry({firstUploadId});
        QTRY_VERIFY(indexOf(firstAssetId) >= 0);
        QCOMPARE(backend.rowModel()->assetAt(backend.focusedIndex()).value("filename").toString(), secondName);
        uploads->retry({});
        QTRY_VERIFY(indexOf(secondAssetId) >= 0);
        QVERIFY(QFile::remove(modePath));
        backend.refreshNow();
        QTRY_COMPARE(uploads->failedCount(), 0);
        QTRY_COMPARE(backend.focusedIndex(), indexOf(firstAssetId));
        backend.toggleSelectedWithCurrent(indexOf("A_a"));
        QCOMPARE(backend.selectedCount(), 2);
        backend.clearSelection();

        // 6. Select All + explicit exclusion of an upload placeholder preserves the exclusion.
        QVERIFY(write(modePath, "fail"));
        uploads->addPaths({files + "/Excl"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_COMPARE(uploads->failedCount(), 1);
        QTRY_COMPARE(backend.totalCount(), 9);
        backend.selectAll();
        backend.toggleSelected(0); // exclude placeholder for i.jpg
        QVERIFY(!backend.isSelected(0));
        QVERIFY(write(modePath, "hold_done"));
        uploads->retry({});
        QTRY_COMPARE(indexOf("A_i"), 8);
        QVERIFY(QFile::remove(modePath));
        backend.refreshNow();
        QTRY_COMPARE(uploads->failedCount(), 0);
        QTRY_VERIFY(!backend.isSelected(indexOf("A_i")));
        QCOMPARE(backend.selectedCount(), backend.totalCount() - 1);
        backend.clearSelection();

        // 7. Explicit selection toggle of the replacement during held-done is not undone when done lands.
        QVERIFY(write(modePath, "fail"));
        uploads->addPaths({files + "/Manual"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_COMPARE(uploads->failedCount(), 1);
        QTRY_COMPARE(backend.totalCount(), 10);
        backend.toggleSelected(0);
        QVERIFY(write(modePath, "hold_done"));
        uploads->retry({});
        QTRY_COMPARE(indexOf("A_j"), 9);
        // User explicitly selects then deselects A_j before upload_state done arrives.
        backend.toggleSelected(indexOf("A_j"));
        backend.toggleSelected(indexOf("A_j"));
        QVERIFY(!backend.isSelected(indexOf("A_j")));
        QVERIFY(QFile::remove(modePath));
        backend.refreshNow();
        QTRY_COMPARE(uploads->failedCount(), 0);
        QTRY_COMPARE(uploads->pendingCount(), 0);
        QVERIFY(!backend.isSelected(indexOf("A_j")));
    }

    // Q29 album targets (#237): files added to a user album show in it at once and join it in
    // A drop on New Album always asks first, with the album's name (Q29, #237): Cancel makes
    // nothing; Add creates the album in iCloud, then the files go into it, with no Undo window.
    void uploadsIntoANewAlbumAskForItsNameFirst() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        const QString files = dir.filePath("files");
        QVERIFY(QDir().mkpath(files + "/Beach"));
        for (const char *name : {"Beach/a.jpg", "Beach/b.jpg", "c.jpg"})
            QVERIFY(write(files + "/" + name, tinyJpeg()));
        const auto commands = [&](const QString &cmd) {
            QList<QJsonObject> out;
            for (const QByteArray &line : readFile(script.left(script.size() - 3) + ".commands").split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("cmd").toString() == cmd)
                    out << o;
            }
            return out;
        };
        const auto albumNamed = [](chitra::Backend &b, const QString &title) {
            for (const QVariant &a : b.userAlbums())
                if (a.toMap().value("title").toString() == title)
                    return a.toMap().value("albumId").toString();
            return QString();
        };

        chitra::Backend backend(opts, new FakeFilePicker);
        chitra::UploadController *uploads = backend.uploads();
        QTRY_VERIFY(backend.canUpload() && backend.canAlbums());

        // A folder suggests its own name; Cancel makes nothing and sends nothing.
        uploads->addPaths({files + "/Beach"}, chitra::uploads::kNewAlbum);
        QTRY_COMPARE(uploads->confirmText(), QString("Add 2 files to a new album?"));
        QCOMPARE(uploads->confirmAlbumName(), QString("Beach"));
        uploads->confirm(false);
        QVERIFY(uploads->confirmAlbumName().isEmpty());
        QTest::qWait(100);
        QVERIFY(commands("album_create").isEmpty());
        QVERIFY(commands("upload").isEmpty());

        // Add with the name as typed: the album is made first, then the files go into it.
        uploads->addPaths({files + "/Beach"}, chitra::uploads::kNewAlbum);
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true, "  Beach 2026 ");
        QTRY_COMPARE(commands("upload").size(), 1);
        QCOMPARE(commands("album_create").size(), 1);
        QCOMPARE(commands("album_create").first().value("title").toString(), QString("Beach 2026"));
        QTRY_VERIFY(!albumNamed(backend, "Beach 2026").isEmpty());
        const QString albumId = albumNamed(backend, "Beach 2026");
        QCOMPARE(commands("upload").first().value("album_id").toString(), albumId);
        QCOMPARE(commands("upload").first().value("files").toArray().size(), 2);
        QVERIFY(!commands("upload").first().value("hold").toBool()); // asked already: no Undo
        QVERIFY(uploads->undoText().isEmpty());
        backend.openAlbum("icloud", albumId);
        const auto shown = [&] {
            QStringList ids;
            for (int i = 0; i < backend.totalCount(); ++i)
                ids << backend.rowModel()->assetAt(i).value("assetId").toString();
            ids.sort();
            return ids;
        };
        QTRY_COMPARE(shown(), QStringList({"A_a", "A_b"})); // placeholders first, then the photos

        // Loose files suggest "New Album", which a blank name falls back to.
        uploads->addPaths({files + "/c.jpg"}, chitra::uploads::kNewAlbum);
        QTRY_COMPARE(uploads->confirmAlbumName(), QString("New Album"));
        uploads->confirm(true, "   ");
        QTRY_COMPARE(commands("album_create").size(), 2);
        QCOMPARE(commands("album_create").last().value("title").toString(), QString("New Album"));
        QTRY_COMPARE(commands("upload").size(), 2);
        // Done before the next: a batch is turned away while the last one is being queued.
        QTRY_VERIFY(!albumNamed(backend, "New Album").isEmpty()); // the album list refreshes on its own
        backend.openAlbum("icloud", albumNamed(backend, "New Album"));
        QTRY_COMPARE(shown(), QStringList({"A_c"}));

        // iCloud refuses the album: it says so, and no file is sent.
        QVERIFY(write(script.left(script.size() - 3) + ".mode", "create_fails"));
        uploads->addPaths({files + "/c.jpg"}, chitra::uploads::kNewAlbum);
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true, "Gone");
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t create “Gone” in iCloud. Nothing was added."));
        QCOMPARE(commands("album_create").size(), 3);
        QCOMPARE(commands("upload").size(), 2);
    }

    // #436: another program proposes an album. Nothing is sent before create(), then exactly one
    // album_create and one album_add; every other ending sends nothing and says why.
    void albumProposalWritesOnlyWhenConfirmed() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
        }
        QVERIFY(execSql(dbPath,
                        "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
                        " ('icloud_shared', 'icloud_shared', 'Shared');"
                        "INSERT INTO assets (source_id, asset_id, master_id, zone_name, capture_epoch_ms, local_day,"
                        " is_hidden, is_deleted) VALUES"
                        " ('icloud', 'P1', 'P1', 'PrimarySync', 1757678400000, 20250912, 0, 0),"
                        " ('icloud', 'P2', 'P2', 'PrimarySync', 1757678300000, 20250912, 0, 0),"
                        " ('icloud', 'HID', 'HID', 'PrimarySync', 1757678200000, 20250912, 1, 0),"
                        " ('icloud', 'DEL', 'DEL', 'PrimarySync', 1757678200000, 20250912, 0, 1),"
                        " ('icloud', 'HELD', 'HELD', 'PrimarySync', 1757678200000, 20250912, 0, 0),"
                        " ('icloud', 'SLIB', 'SLIB', 'SharedSync-A', 1757678200000, 20250912, 0, 0),"
                        " ('icloud_shared', 'SALB', 'SALB', '', 1757678200000, 20250912, 0, 0);"
                        "INSERT INTO pending_deletions (source_id, asset_id) VALUES ('icloud', 'HELD');"));
        const QString script = dir.filePath("upload.py");
        const QString mode = dir.filePath("upload.mode");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        const auto commands = [&] {
            QList<QJsonObject> out;
            for (const QByteArray &line : readFile(dir.filePath("upload.commands")).split('\n'))
                if (const QJsonObject o = QJsonDocument::fromJson(line).object(); !o.isEmpty())
                    out << o;
            return out;
        };
        QList<QJsonObject> answers;
        const auto answer = [&answers](const QString &json) { answers << QJsonDocument::fromJson(json.toUtf8()).object(); };
        const auto outcome = [&] { return answers.isEmpty() ? QString() : answers.last().value("outcome").toString(); };
        const auto skipped = [&] {
            QStringList out;
            for (const QJsonValue &v : answers.last().value("skipped").toArray())
                out << v.toObject().value("id").toString() + ": " + v.toObject().value("reason").toString();
            return out;
        };

        auto backend = std::make_unique<chitra::Backend>(opts, new FakeFilePicker);
        chitra::AlbumProposal *proposal = backend->albumProposal();
        QSignalSpy asked(proposal, &chitra::AlbumProposal::asked);
        QTRY_VERIFY(backend->canAlbums());

        // Only photos that can be added are shown, those of the Shared Library among them (#627);
        // cancelling sends nothing.
        proposal->propose("  <b>Trip</b> ", {"P2", "HID", "P1", "P2", "DEL", "HELD", "SLIB", "SALB", "nope"}, "token", answer);
        QTRY_VERIFY(proposal->asking());
        QCOMPARE(asked.size(), 1);
        QCOMPARE(asked.first().first().toString(), QString("token"));
        QCOMPARE(proposal->title(), QString("<b>Trip</b>"));
        QCOMPARE(proposal->photos().size(), 3);
        QCOMPARE(proposal->photos().at(0).toMap().value("key").toString(), QString("icloud|P2"));
        QCOMPARE(proposal->photos().at(1).toMap().value("key").toString(), QString("icloud|P1"));
        QCOMPARE(proposal->photos().at(2).toMap().value("key").toString(), QString("icloud|SLIB"));
        QCOMPARE(proposal->leftOut(), 5);
        QVERIFY(answers.isEmpty());

        // A second one meanwhile is refused; the first stays.
        proposal->propose("Other", {"P1"}, {}, answer);
        QCOMPARE(answers.size(), 1);
        QCOMPARE(outcome(), QString("unavailable"));
        QCOMPARE(answers.last().value("reason").toString(), QString("busy"));
        QCOMPARE(proposal->title(), QString("<b>Trip</b>"));

        proposal->cancel();
        QCOMPARE(answers.size(), 2);
        QCOMPARE(outcome(), QString("cancelled"));
        QCOMPARE(answers.last().value("requested").toInt(), 8);
        QCOMPARE(skipped(), (QStringList{"HID: no photo with this id", "DEL: no photo with this id",
                                         "HELD: no photo with this id",
                                         "SALB: in a Shared Album: only photos of your own library can be added",
                                         "nope: no photo with this id"}));
        QVERIFY(!proposal->asking());
        proposal->create(); // too late
        QTest::qWait(100);
        QVERIFY(commands().isEmpty());

        // Refused without a sheet.
        proposal->propose("Trip", {"nope", "HID"}, {}, answer);
        QTRY_COMPARE(answers.size(), 3);
        QCOMPARE(answers.last().value("reason").toString(), QString("no_photos"));
        QStringList many;
        for (int i = 0; i <= chitra::AlbumProposal::kMaxPhotos; ++i)
            many << QString::number(i);
        proposal->propose("Trip", many, {}, answer);
        proposal->propose("  ", {"P1"}, {}, answer);
        proposal->propose("a\nb", {"P1"}, {}, answer);
        proposal->propose(QString(256, 'x'), {"P1"}, {}, answer);
        QCOMPARE(answers.size(), 7);
        for (int i = 3; i < 7; ++i)
            QCOMPARE(answers.at(i).value("reason").toString(), QString("invalid"));
        QCOMPARE(asked.size(), 1);

        // Create: one album_create, then one album_add with the photos in order.
        proposal->propose("Trip", {"P2", "P1", "nope"}, {}, answer);
        QTRY_VERIFY(proposal->asking());
        proposal->create();
        QVERIFY(!proposal->asking());
        proposal->create(); // a second press
        QTRY_COMPARE(answers.size(), 8);
        QCOMPARE(outcome(), QString("created"));
        QCOMPARE(answers.last().value("added").toInt(), 2);
        QCOMPARE(answers.last().value("requested").toInt(), 3);
        QCOMPARE(skipped(), QStringList{"nope: no photo with this id"});
        QCOMPARE(commands().size(), 2);
        QCOMPARE(commands().at(0).value("cmd").toString(), QString("album_create"));
        QCOMPARE(commands().at(0).value("title").toString(), QString("Trip"));
        const QString albumId = answers.last().value("album_id").toString();
        QCOMPARE(commands().at(1).value("cmd").toString(), QString("album_add"));
        QCOMPARE(commands().at(1).value("album_id").toString(), albumId);
        QCOMPARE(commands().at(1).value("asset_ids").toArray(), (QJsonArray{"P2", "P1"}));
        QCOMPARE(backend->noticeMessage(), QString("Created “Trip” with 2 items."));
        // The album is in the sidebar, with its photos, and the view didn't change.
        const auto count = [&] {
            for (const QVariant &a : backend->userAlbums())
                if (a.toMap().value("albumId").toString() == albumId)
                    return a.toMap().value("itemCount").toInt();
            return -1;
        };
        QTRY_COMPARE(count(), 2);
        QCOMPARE(backend->activeView(), QString("all"));

        // iCloud takes only some: the album exists, and the rest is reported.
        QVERIFY(write(mode, "add_fails:not_addable,refused"));
        proposal->propose("Part", {"P1", "SLIB", "P2"}, {}, answer);
        QTRY_VERIFY(proposal->asking());
        proposal->create();
        QTRY_COMPARE(answers.size(), 9);
        QCOMPARE(outcome(), QString("created"));
        QCOMPARE(answers.last().value("reason").toString(), QString("incomplete"));
        QCOMPARE(answers.last().value("added").toInt(), 1);
        QCOMPARE(skipped(), (QStringList{"SLIB: iCloud can't put it in an album", "P2: iCloud refused it"}));
        QCOMPARE(backend->errorMessage(), QString("Created “Part”, but 2 items couldn’t be added."));

        // iCloud refuses the album: no photos are sent.
        QVERIFY(write(mode, "create_fails"));
        proposal->propose("Gone", {"P1"}, {}, answer);
        QTRY_VERIFY(proposal->asking());
        proposal->create();
        QTRY_COMPARE(answers.size(), 10);
        QCOMPARE(outcome(), QString("failed"));
        // It may be there all the same: the window says to check, as the answer does.
        QTRY_COMPARE(backend->errorMessage(), QString("iCloud didn’t confirm “Gone”. Check your albums before trying again."));
        QCOMPARE(commands().size(), 5);
        QCOMPARE(commands().last().value("cmd").toString(), QString("album_create"));

        // The sidecar dies with the photos under way: said so, and nothing is sent again.
        QVERIFY(write(mode, "add_exits"));
        proposal->propose("Cut", {"P1"}, {}, answer);
        QTRY_VERIFY(proposal->asking());
        proposal->create();
        QTRY_COMPARE(answers.size(), 11);
        QCOMPARE(outcome(), QString("created"));
        QCOMPARE(answers.last().value("added").toInt(), 0);
        QCOMPARE(skipped(), QStringList{"P1: not confirmed by iCloud: it may be in the album"});
        QCOMPARE(commands().size(), 7);

        // Offline now: refused, with the reason.
        QTRY_VERIFY(!backend->canAlbums());
        proposal->propose("Trip", {"P1"}, {}, answer);
        QCOMPARE(answers.size(), 12);
        QCOMPARE(answers.last().value("reason").toString(), QString("not_connected"));

        // Signed in, but the libraries aren't open (yet): the sheet shows why Create is off, and
        // create() does nothing. Quitting then answers for the user.
        backend.reset();
        QVERIFY(write(mode, "no_albums"));
        backend = std::make_unique<chitra::Backend>(opts, new FakeFilePicker);
        proposal = backend->albumProposal();
        QTRY_COMPARE(backend->authState(), QString("authenticated"));
        proposal->propose("Trip", {"P1"}, {}, answer);
        QTRY_VERIFY(proposal->asking());
        QCOMPARE(proposal->blocked(), QString("Connecting to iCloud…"));
        proposal->create();
        QVERIFY(proposal->asking());
        backend.reset();
        QCOMPARE(answers.size(), 13);
        QCOMPARE(outcome(), QString("cancelled"));
        QCOMPARE(answers.last().value("reason").toString(), QString("closed"));
        QCOMPARE(commands().size(), 7);
    }

    // The session stays signed in when its libraries can't be opened. The sheet must not wait for
    // that for good: it covers what could try again.
    void albumProposalEndsWhenTheLibrariesCannotBeOpened() {
        ProposalRig rig;
        QVERIFY(rig.start("no_albums"));
        QTRY_COMPARE(rig.backend->authState(), QString("authenticated"));
        rig.propose();
        QTRY_VERIFY(rig.backend->albumProposal()->asking());
        QCOMPARE(rig.backend->albumProposal()->blocked(), QString("Connecting to iCloud…"));
        QVERIFY(rig.setMode("libraries_fail"));
        rig.backend->refreshNow();
        QTRY_COMPARE(rig.answers.size(), 1);
        QCOMPARE(rig.last("outcome"), QString("unavailable"));
        QCOMPARE(rig.last("reason"), QString("not_connected"));
        QVERIFY(!rig.backend->albumProposal()->asking());
        QVERIFY(rig.backend->errorMessage().contains("isn’t connected"));
        QCOMPARE(rig.backend->authState(), QString("authenticated"));
        // And the next one doesn't open a sheet that can only wait.
        rig.propose();
        QCOMPARE(rig.answers.size(), 2);
        QCOMPARE(rig.last("reason"), QString("not_connected"));
        QVERIFY(!QFile::exists(rig.dir.filePath("upload.commands")));
    }

    // Photos whose write was cut off may be in the album: that isn't "couldn't be added".
    void albumProposalTellsUnconfirmedPhotosFromRefusedOnes() {
        ProposalRig rig;
        QVERIFY(rig.start("add_exits"));
        QTRY_VERIFY(rig.backend->canAlbums());
        rig.propose();
        QTRY_VERIFY(rig.backend->albumProposal()->asking());
        QStringList said;
        connect(rig.backend.get(), &chitra::Backend::noticeChanged, this, [&] { said << rig.backend->errorMessage(); });
        rig.backend->albumProposal()->create();
        QTRY_COMPARE(rig.answers.size(), 1);
        QCOMPARE(rig.last("outcome"), QString("created"));
        QCOMPARE(rig.last("reason"), QString("unconfirmed"));
        QVERIFY2(rig.last("message").contains("may be in it too"), qPrintable(rig.last("message")));
        for (const QJsonValue &photo : rig.answers.last().value("skipped").toArray())
            QCOMPARE(photo.toObject().value("reason").toString(), QString("not confirmed by iCloud: it may be in the album"));
        QCOMPARE(rig.answers.last().value("skipped").toArray().size(), 2);
        // It is what stays on screen, after the notice that the sidecar stopped.
        QTRY_COMPARE(rig.backend->errorMessage(),
                     QString("Created “Trip”, but iCloud didn’t confirm adding 2 items. Check the album before trying again."));
        QTest::qWait(100);
        QCOMPARE(rig.backend->errorMessage(),
                 QString("Created “Trip”, but iCloud didn’t confirm adding 2 items. Check the album before trying again."));
        QVERIFY2(said.size() >= 2, qPrintable(said.join('|'))); // the sidecar's own notice came too
    }

    // #686: Shared Library photos that iCloud isn't ready to put in an album wait for a later sync.
    // The answer says so, and the photos are neither skipped nor "couldn't be added".
    void albumProposalSaysWhichPhotosWait() {
        ProposalRig rig;
        QVERIFY(rig.start("add_waits:1"));
        QTRY_VERIFY(rig.backend->canAlbums());
        rig.propose();
        QTRY_VERIFY(rig.backend->albumProposal()->asking());
        rig.backend->albumProposal()->create();
        QTRY_COMPARE(rig.answers.size(), 1);
        QCOMPARE(rig.last("outcome"), QString("created"));
        QCOMPARE(rig.last("reason"), QString("waiting"));
        QCOMPARE(rig.answers.last().value("added").toInt(), 1);
        const QJsonArray skipped = rig.answers.last().value("skipped").toArray();
        QCOMPARE(skipped.size(), 1);
        QCOMPARE(skipped.at(0).toObject().value("id").toString(), QString("P2"));
        QCOMPARE(skipped.at(0).toObject().value("reason").toString(), QString("will be added later, once iCloud is ready for it"));
        QCOMPARE(rig.backend->noticeMessage(), QString("Created “Trip”; 1 items will be added later."));
        QCOMPARE(rig.backend->errorMessage(), QString());
        QTRY_COMPARE(rig.backend->waitingAlbumAdds(), 1);
    }

    // #573: the user adds photos to one of their albums. Nothing is sent before addTo(), then one
    // album_add with exactly the photos that were chosen when the sheet opened.
    void pickedAlbumGetsExactlyTheChosenPhotos() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums());
        QTRY_COMPARE(rig.backend->userAlbums().size(), 3);
        chitra::AlbumPicker *picker = rig.picker();

        // Uploads are left out and counted, and so is one hidden since it was read. A photo of
        // the Shared Library is offered and sent like any other (#627): only the sidecar can tell if iCloud takes it.
        rig.select({"P3", "SLIB", "HID", "upload|u1", "P1"});
        QCOMPARE(rig.backend->selectedCount(), 5);
        QVERIFY(execSql(rig.dbPath(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'HID';"));
        const QVariantMap target = rig.backend->albumTarget();
        QVERIFY(target.value("available").toBool() && target.value("enabled").toBool());
        QCOMPARE(target.value("count").toInt(), 4);
        picker->open();
        QVERIFY(picker->checking());
        QTRY_VERIFY(picker->asking());
        QCOMPARE(picker->count(), 3);
        QCOMPARE(picker->leftOut(), 2);

        // The albums photos can go into, also inside a folder, and the Shared Album that takes posts;
        // no folder, and not the Shared Album that doesn't.
        const auto offered = [&] {
            QStringList out;
            for (const QVariant &a : picker->albums())
                out << a.toMap().value("albumId").toString();
            out.sort();
            return out;
        };
        QCOMPARE(offered(), (QStringList{"INNER", "PARTY", "TRIP"}));
        QCOMPARE(picker->albums().last().toMap().value("albumId").toString(), QString("PARTY")); // below the user's own
        QCOMPARE(picker->albums().last().toMap().value("shared"), QVariant(true));
        QCOMPARE(picker->albums().first().toMap().value("shared"), QVariant(false));

        // Cancelled: nothing is sent, and too late is too late.
        picker->cancel();
        QVERIFY(picker->idle());
        picker->addTo("TRIP");
        picker->create("Late");
        QTest::qWait(100);
        QVERIFY(rig.commands().isEmpty());

        // Selecting something else while the sheet is up changes nothing about what is sent.
        rig.select({"P3", "SLIB", "P1"});
        picker->open();
        QTRY_VERIFY(picker->asking());
        rig.select({"P2", "P4"});
        picker->addTo("FOLD"); // not among the albums offered
        picker->addTo("SH1");
        picker->addTo("PARTY"); // only postTo(), behind the question, writes to a Shared Album
        QVERIFY(picker->asking());
        picker->addTo("TRIP");
        QVERIFY(!picker->asking());
        QCOMPARE(rig.backend->noticeMessage(), QString("Adding 3 photos to “Trip”…"));
        // While that is under way another is refused, with one line, and so is a second answer.
        picker->addTo("TRIP");
        picker->open();
        QCOMPARE(rig.backend->noticeMessage(), QString("Still adding the last photos. Try again in a moment."));
        rig.backend->clearNotice();
        picker->openNew();
        QCOMPARE(rig.backend->noticeMessage(), QString("Still adding the last photos. Try again in a moment."));
        QVERIFY(!picker->asking() && !picker->checking());
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Added 3 photos to “Trip”."));
        QVERIFY(picker->idle());
        QTest::qWait(100);
        QCOMPARE(rig.commands().size(), 1);
        QCOMPARE(rig.commands().first().value("cmd").toString(), QString("album_add"));
        QCOMPARE(rig.commands().first().value("album_id").toString(), QString("TRIP"));
        QCOMPARE(AlbumRig::ids(rig.commands().first()), (QStringList{"P1", "P3", "SLIB"})); // in the grid's order
        QCOMPARE(rig.backend->selectedCount(), 2); // kept
        QCOMPARE(rig.backend->activeView(), QString("all"));

        // They are in the album. It isn't offered while it is open.
        rig.backend->openAlbum("icloud", "TRIP");
        QTRY_COMPARE(rig.shown(), (QStringList{"P1", "P3", "P4", "SLIB"}));
        rig.select({"P1"});
        picker->open();
        QTRY_VERIFY(picker->asking());
        QCOMPARE(offered(), (QStringList{"INNER", "PARTY"}));
        picker->cancel();

        // In a closed folder too.
        rig.backend->toggleAlbumFolder("FOLD");
        QCOMPARE(rig.backend->userAlbums().size(), 2);
        rig.backend->clearSelection();
        rig.backend->openViewer(rig.index("P3")); // the viewer's photo
        picker->open();
        QTRY_VERIFY(picker->asking());
        QCOMPARE(offered(), (QStringList{"INNER", "PARTY"}));
        picker->addTo("INNER");
        QTRY_COMPARE(rig.commands().size(), 2);
        QCOMPARE(rig.commands().last().value("album_id").toString(), QString("INNER"));
        QCOMPARE(AlbumRig::ids(rig.commands().last()), QStringList{"P3"});
        QTRY_VERIFY(picker->idle());

        // A viewer with its own list of photos, as Places and `chitra show` open it: the photo on
        // screen, not the grid's.
        rig.backend->closeViewer();
        rig.backend->setFocusedIndex(rig.index("P1"));
        rig.backend->openViewerForKeys({"icloud|P4", "icloud|P2"}, 1);
        QTRY_COMPARE(rig.backend->viewerAsset().value("assetId").toString(), QString("P2"));
        picker->open();
        QTRY_VERIFY(picker->asking());
        QCOMPARE(picker->count(), 1);
        picker->addTo("INNER");
        QTRY_COMPARE(rig.commands().size(), 3);
        QCOMPARE(AlbumRig::ids(rig.commands().last()), QStringList{"P2"});
        QTRY_VERIFY(picker->idle());
    }

    void pickedNewAlbumIsCreatedThenFilled() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums());
        chitra::AlbumPicker *picker = rig.picker();
        rig.select({"P2", "P1"});
        picker->open();
        QTRY_VERIFY(picker->asking());
        for (const QString &bad : {QString(), QString("  "), QString(256, 'x'), QString("a\nb"), QString("a\u2028b"), QString("a\x1b")}) {
            QVERIFY(!picker->titleOk(bad));
            picker->create(bad);
            QVERIFY(picker->asking());
        }
        QTest::qWait(100);
        QVERIFY(rig.commands().isEmpty());
        picker->create("  Beach ");
        picker->create("Beach"); // a second press
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Created “Beach” with 2 items."));
        QCOMPARE(rig.commands().size(), 2);
        QCOMPARE(rig.commands().at(0).value("cmd").toString(), QString("album_create"));
        QCOMPARE(rig.commands().at(0).value("title").toString(), QString("Beach"));
        QCOMPARE(rig.commands().at(1).value("cmd").toString(), QString("album_add"));
        const QString album = QStringLiteral("NEW%1").arg(rig.commands().at(0).value("id").toInt());
        QCOMPARE(rig.commands().at(1).value("album_id").toString(), album);
        QCOMPARE(AlbumRig::ids(rig.commands().at(1)), (QStringList{"P1", "P2"}));
        QCOMPARE(rig.backend->activeView(), QString("all")); // stays with the photos
        QTRY_VERIFY(rig.backend->userAlbums().size() == 4);

        // Not created: no photo is sent.
        for (const auto &[mode, message] : {std::pair<const char *, const char *>
                 {"create_busy", "Couldn’t create “Gone” in iCloud. Nothing was added."},
                 {"create_raises", "Couldn’t create “Gone” in iCloud. Nothing was added."},
                 {"create_fails", "iCloud didn’t confirm “Gone”. Check your albums before trying again."}}) {
            const int before = rig.commands().size();
            QVERIFY(rig.setMode(mode));
            picker->open();
            QTRY_VERIFY(picker->asking());
            picker->create("Gone");
            QTRY_COMPARE(rig.backend->errorMessage(), QString::fromUtf8(message));
            QVERIFY(picker->idle());
            QCOMPARE(rig.commands().size(), before + 1);
            QCOMPARE(rig.commands().last().value("cmd").toString(), QString("album_create"));
        }

        // Created, but iCloud took only some.
        QVERIFY(rig.setMode("add_partly"));
        picker->open();
        QTRY_VERIFY(picker->asking());
        picker->create("Part");
        QTRY_COMPARE(rig.backend->errorMessage(), QString("Created “Part”, but 1 items couldn’t be added."));

        // An empty one: only album_create, and it opens.
        QVERIFY(rig.setMode(""));
        const int before = rig.commands().size();
        picker->openNew();
        QVERIFY(picker->asking());
        QCOMPARE(picker->count(), 0);
        picker->addTo("TRIP"); // there is nothing to add
        QVERIFY(picker->asking());
        picker->create("Empty");
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Created “Empty”."));
        QTRY_COMPARE(rig.backend->activeAlbumTitle(), QString("Empty"));
        QCOMPARE(rig.backend->activeView(), QString("album"));
        QTRY_COMPARE(rig.backend->totalCount(), 0);
        QTest::qWait(100);
        QCOMPARE(rig.commands().size(), before + 1);

        // Not over a view the user went to while iCloud made it.
        picker->openNew();
        picker->create("Unseen");
        rig.backend->setView("favorites");
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Created “Unseen”."));
        const auto listed = [&](const QString &title) {
            for (const QVariant &a : rig.backend->userAlbums())
                if (a.toMap().value("title").toString() == title)
                    return true;
            return false;
        };
        QTRY_VERIFY(listed("Unseen"));
        QTest::qWait(100);
        QCOMPARE(rig.backend->activeView(), QString("favorites"));

        // Nor after a look at a photo meanwhile, back in the same view.
        rig.backend->setView("all");
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        picker->openNew();
        picker->create("Behind");
        rig.backend->openViewer(rig.index("P1"));
        QVERIFY(rig.backend->viewerOpen());
        rig.backend->closeViewer();
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Created “Behind”."));
        QTRY_VERIFY(listed("Behind"));
        QTest::qWait(100);
        QCOMPARE(rig.backend->activeView(), QString("all"));
    }

    // Each way iCloud, or the sidecar, can leave photos out: one line, nothing sent again, and
    // the album shows only the photos that were added.
    void pickedAlbumSaysWhatWasNotAdded_data() {
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<QString>("message");
        QTest::addColumn<QStringList>("inAlbum"); // P4 was there before
        const QString check = "iCloud didn’t confirm adding %1 photos to “Trip”. Check the album before trying again.";
        QTest::newRow("not-addable") << QByteArray("add_fails:not_addable") << QString("1 photos couldn’t be added to “Trip”.")
            << QStringList{"P1", "P2", "P4"};
        QTest::newRow("refused") << QByteArray("add_fails:refused,refused") << QString("2 photos couldn’t be added to “Trip”.")
            << QStringList{"P1", "P4"};
        QTest::newRow("not-confirmed") << QByteArray("add_fails:not_confirmed") << check.arg(1)
            << QStringList{"P1", "P2", "P4"};
        QTest::newRow("unknown-code") << QByteArray("add_fails:whatever") << check.arg(1)
            << QStringList{"P1", "P2", "P4"};
        QTest::newRow("mixed") << QByteArray("add_fails:refused,not_confirmed,not_addable") << check.arg(3)
            << QStringList{"P4"}; // all three
        QTest::newRow("busy") << QByteArray("add_turned_down:write_busy") << QString("3 photos couldn’t be added to “Trip”.")
            << QStringList{"P4"};
        QTest::newRow("album-gone") << QByteArray("add_turned_down:album_unavailable") << QString("3 photos couldn’t be added to “Trip”.")
            << QStringList{"P4"};
        QTest::newRow("no-word-on-any") << QByteArray("add_turned_down:album_add_failed") << check.arg(3)
            << QStringList{"P4"};
        QTest::newRow("sidecar-exits") << QByteArray("add_exits") << check.arg(3)
            << QStringList{"P4"};
    }
    void pickedAlbumSaysWhatWasNotAdded() {
        QFETCH(QByteArray, mode);
        QFETCH(QString, message);
        QFETCH(QStringList, inAlbum);
        AlbumRig rig;
        QVERIFY(rig.start(mode));
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty());
        rig.select({"P1", "P2", "P3"});
        rig.picker()->open();
        QTRY_VERIFY(rig.picker()->asking());
        rig.picker()->addTo("TRIP");
        QTRY_COMPARE(rig.backend->errorMessage(), message); // also after "Sync stopped unexpectedly"
        QVERIFY(rig.picker()->idle());
        rig.backend->refreshNow(); // starts the sidecar again if it is gone
        QTRY_VERIFY(rig.backend->canAlbums());
        QTest::qWait(100);
        QCOMPARE(rig.commands().size(), 1);
        rig.backend->openAlbum("icloud", "TRIP");
        QTRY_COMPARE(rig.shown(), inAlbum);
    }

    // #686: photos iCloud isn't ready for yet wait, and one line says so; the iCloud menu counts them
    // until a sync adds them or the user cancels.
    void pickedAlbumSaysWhichPhotosWait() {
        AlbumRig rig;
        QVERIFY(rig.start("add_waits:1"));
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty());
        chitra::AlbumPicker *picker = rig.picker();
        QCOMPARE(rig.backend->waitingAlbumAdds(), 0);
        QSignalSpy told(rig.backend.get(), &chitra::Backend::albumWaitingChanged);

        // Some added, the last one waits.
        rig.select({"P1", "P2", "SLIB"});
        picker->open();
        QTRY_VERIFY(picker->asking());
        picker->addTo("TRIP");
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Added to “Trip”; 1 photos will be added later."));
        QVERIFY(picker->idle());
        QCOMPARE(rig.backend->errorMessage(), QString());
        QCOMPARE(rig.backend->waitingAlbumAdds(), 1);
        QCOMPARE(rig.backend->waitingAlbumTitle(), QString("Trip"));
        QVERIFY(!told.isEmpty());
        rig.backend->openAlbum("icloud", "TRIP");
        QTRY_COMPARE(rig.shown(), (QStringList{"P1", "P2", "P4"})); // SLIB isn't in it yet
        rig.backend->setView("all");
        QTRY_COMPARE(rig.backend->totalCount(), 7);

        // All of them wait.
        QVERIFY(rig.setMode("add_waits:2"));
        rig.select({"P3", "SLIB"});
        picker->open();
        QTRY_VERIFY(picker->asking());
        picker->addTo("INNER");
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("2 photos will be added to “Inner” later."));
        QCOMPARE(rig.backend->waitingAlbumAdds(), 3);
        QCOMPARE(rig.backend->waitingAlbumTitle(), QString()); // two albums

        // A new album whose photos wait.
        rig.select({"SLIB"});
        QVERIFY(rig.setMode("add_waits:1"));
        picker->open();
        QTRY_VERIFY(picker->asking());
        picker->create("Beach");
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Created “Beach”; 1 items will be added later."));
        QCOMPARE(rig.backend->activeView(), QString("all")); // it isn't opened as an empty album
        QCOMPARE(rig.backend->waitingAlbumAdds(), 4);

        // Cancel: one command, and nothing waits.
        const int before = rig.commands().size();
        rig.backend->cancelWaitingAlbumAdds();
        QTRY_COMPARE(rig.backend->waitingAlbumAdds(), 0);
        QCOMPARE(rig.commands().size(), before + 1);
        QCOMPARE(rig.commands().last().value("cmd").toString(), QString("album_waiting_cancel"));
        rig.backend->cancelWaitingAlbumAdds(); // nothing waits: nothing is sent
        QTest::qWait(100);
        QCOMPARE(rig.commands().size(), before + 1);
    }

    // #686: Cancel Adding is offered only while it can be sent: when the sidecar stops, what waits is
    // forgotten until the next one's hello says it again.
    void waitingAlbumAddsAreForgottenWhenTheSidecarStops() {
        AlbumRig rig;
        QVERIFY(rig.start("add_waits:1"));
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty());
        chitra::AlbumPicker *picker = rig.picker();
        rig.select({"P1", "SLIB"});
        picker->open();
        QTRY_VERIFY(picker->asking());
        picker->addTo("TRIP");
        QTRY_COMPARE(rig.backend->waitingAlbumAdds(), 1);
        QCOMPARE(rig.backend->waitingAlbumTitle(), QString("Trip"));
        QTRY_VERIFY(picker->idle());

        QVERIFY(rig.setMode("add_exits"));
        rig.select({"P2"});
        picker->open();
        QTRY_VERIFY(picker->asking());
        picker->addTo("TRIP");
        QTRY_COMPARE(rig.backend->waitingAlbumAdds(), 0);
        QCOMPARE(rig.backend->waitingAlbumTitle(), QString());
        const int before = rig.commands().size();
        rig.backend->cancelWaitingAlbumAdds(); // nothing is offered: nothing is sent
        QTest::qWait(100);
        QCOMPARE(rig.commands().size(), before);
    }

    // #632: photos are posted to a Shared Album. Only postTo() sends, once: the album and the photos
    // of the open sheet.
    void postedToASharedAlbumOnce() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canSharedAlbums() && rig.backend->sharedAlbums().size() == 2);
        chitra::AlbumPicker *picker = rig.picker();
        rig.select({"P3", "SLIB", "P1"});
        picker->postTo("PARTY"); // nothing was asked
        picker->open();
        QTRY_VERIFY(picker->asking());
        rig.select({"P2", "P4"});
        for (const char *other : {"TRIP", "INNER", "FOLD", "SH1", "nope", ""})
            picker->postTo(other); // the user's own, and what isn't offered
        picker->addTo("PARTY");
        picker->stopPosting(); // nothing to stop
        QTest::qWait(100);
        QVERIFY(picker->asking() && !picker->posting());
        QVERIFY(rig.commands().isEmpty());

        picker->postTo("PARTY");
        picker->postTo("PARTY"); // a second press
        QVERIFY(!picker->asking() && picker->posting() && !picker->idle());
        QCOMPARE(rig.backend->noticeMessage(), QString("Posting 3 photos to “Party”…"));
        QCOMPARE(picker->postTitle(), QString("Party"));
        picker->open();
        QCOMPARE(rig.backend->noticeMessage(), QString("Still adding the last photos. Try again in a moment."));
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Posted 3 photos to “Party”."));
        QVERIFY(picker->idle() && !picker->posting());
        picker->stopPosting(); // too late
        QTest::qWait(100);
        QCOMPARE(rig.commands().size(), 1);
        QCOMPARE(rig.commands().first().value("cmd").toString(), QString("shared_album_add"));
        QCOMPARE(rig.commands().first().value("album_id").toString(), QString("PARTY"));
        QCOMPARE(AlbumRig::ids(rig.commands().first()), (QStringList{"P1", "P3", "SLIB"})); // in the grid's order
    }

    // Each way a post can end short: one line, nothing sent again.
    void postSaysWhatWasNotPosted_data() {
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<QString>("message");
        const QString check = "iCloud didn’t confirm posting %1 photos to “Party”. Check the album before trying again.";
        const QString failed = "%1 photos couldn’t be posted to “Party”.";
        const QString full = "“Party” is full: %1 photos weren’t posted.";
        QTest::newRow("partly") << QByteArray("add_partly") << failed.arg(1);
        QTest::newRow("not-addable") << QByteArray("add_fails:not_addable") << failed.arg(1);
        QTest::newRow("no-file") << QByteArray("add_fails:no_file,refused") << failed.arg(2);
        QTest::newRow("not-sent") << QByteArray("add_fails:not_sent,not_sent,not_sent") << failed.arg(3);
        QTest::newRow("full") << QByteArray("add_fails:album_full,album_full") << full.arg(2);
        QTest::newRow("full-and-refused") << QByteArray("add_fails:refused,album_full") << full.arg(2);
        QTest::newRow("not-confirmed") << QByteArray("add_fails:not_confirmed") << check.arg(1);
        QTest::newRow("not-confirmed-then-not-sent") << QByteArray("add_fails:not_confirmed,not_sent") << check.arg(2);
        QTest::newRow("not-confirmed-and-full") << QByteArray("add_fails:not_confirmed,album_full") << check.arg(2);
        QTest::newRow("unknown-code") << QByteArray("add_fails:whatever") << check.arg(1);
        const QString closed = "“Party” doesn’t take posts any more.";
        QTest::newRow("album-closed") << QByteArray("add_turned_down:album_unavailable") << closed;
        QTest::newRow("album-gone-at-the-listing") << QByteArray("add_closed:not_sent,not_sent,not_sent") << closed;
        QTest::newRow("album-closed-after-one") << QByteArray("add_closed:not_sent,not_sent") << closed;
        QTest::newRow("album-closed-and-not-confirmed") << QByteArray("add_closed:not_confirmed,not_sent") << check.arg(2);
        QTest::newRow("album-closed-and-full") << QByteArray("add_closed:album_full,not_sent") << full.arg(2);
        // The posts of files dropped on a Shared Album hold the sidecar's turn: the user waits for them.
        QTest::newRow("busy") << QByteArray("add_turned_down:write_busy")
                              << QString("Still adding the last photos. Try again in a moment.");
        QTest::newRow("writes-off") << QByteArray("add_turned_down:writes_unavailable") << failed.arg(3);
        QTest::newRow("no-word-on-any") << QByteArray("add_turned_down:shared_album_add_failed") << check.arg(3);
        QTest::newRow("sidecar-exits") << QByteArray("add_exits") << check.arg(3);
    }
    void postSaysWhatWasNotPosted() {
        QFETCH(QByteArray, mode);
        QFETCH(QString, message);
        AlbumRig rig;
        QVERIFY(rig.start(mode));
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canSharedAlbums() && rig.backend->sharedAlbums().size() == 2);
        rig.select({"P1", "P2", "P3"});
        rig.picker()->open();
        QTRY_VERIFY(rig.picker()->asking());
        rig.picker()->postTo("PARTY");
        QTRY_COMPARE(rig.backend->errorMessage(), message); // also after "iCloud sync stopped unexpectedly"
        QVERIFY(rig.picker()->idle() && !rig.picker()->posting());
        rig.backend->refreshNow(); // starts the sidecar again if it is gone
        QTRY_VERIFY(rig.backend->canSharedAlbums());
        QTest::qWait(100);
        QCOMPARE(rig.commands().size(), 1);
    }

    void postCanBeStopped_data() {
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<QString>("notice");
        QTest::addColumn<QString>("error");
        QTest::newRow("stopped") << QByteArray("add_holds") << QString("Stopped: 1 photos were posted to “Party”.") << QString();
        QTest::newRow("and-refused") << QByteArray("add_holds:refused") << QString() << QString("2 photos couldn’t be posted to “Party”.");
        QTest::newRow("and-not-confirmed") << QByteArray("add_holds:not_confirmed") << QString()
            << QString("iCloud didn’t confirm posting 2 photos to “Party”. Check the album before trying again.");
    }
    void postCanBeStopped() {
        QFETCH(QByteArray, mode);
        QFETCH(QString, notice);
        QFETCH(QString, error);
        AlbumRig rig;
        QVERIFY(rig.start(mode));
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canSharedAlbums() && rig.backend->sharedAlbums().size() == 2);
        chitra::AlbumPicker *picker = rig.picker();
        rig.select({"P1", "P2", "P3"});
        picker->open();
        QTRY_VERIFY(picker->asking());
        picker->postTo("PARTY");
        QCOMPARE(picker->postTotal(), 0); // no word yet
        QTRY_COMPARE(picker->postDone(), 1);
        QCOMPARE(picker->postTotal(), 3);
        QVERIFY(picker->posting() && !picker->stopping());

        // Another program's album waits its turn meanwhile.
        QString answer;
        rig.backend->albumProposal()->propose("Theirs", {"P2"}, {}, [&](const QString &json) { answer = json; });
        QVERIFY2(answer.contains("busy"), qPrintable(answer));

        picker->stopPosting();
        QVERIFY(picker->posting() && picker->stopping());
        picker->stopPosting(); // a second press
        QTRY_VERIFY(picker->idle());
        QTRY_COMPARE(rig.backend->errorMessage(), error);
        if (error.isEmpty())
            QCOMPARE(rig.backend->noticeMessage(), notice);
        else
            QVERIFY2(!rig.said.join('|').contains("Stopped"), qPrintable(rig.said.join('|')));
        QVERIFY(!picker->posting() && !picker->stopping() && picker->postTotal() == 0);
        QTest::qWait(100);
        QCOMPARE(rig.commands().size(), 2);
        QCOMPARE(rig.commands().last().value("cmd").toString(), QString("shared_album_cancel"));
        QCOMPARE(rig.commands().last().value("id"), rig.commands().first().value("id"));
    }

    void sharedAlbumsAreOfferedOnlyWithTheCapability() {
        AlbumRig rig;
        QVERIFY(rig.start("no_shared"));
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums() && rig.backend->sharedAlbums().size() == 2);
        QVERIFY(!rig.backend->canSharedAlbums());
        rig.select({"P1"});
        rig.picker()->open();
        QTRY_VERIFY(rig.picker()->asking());
        QCOMPARE(rig.picker()->albums().size(), 2);
        for (const QVariant &a : rig.picker()->albums())
            QVERIFY(!a.toMap().value("shared").toBool());
        rig.picker()->postTo("PARTY");
        QVERIFY(rig.picker()->asking());

        // It goes while the sheet asks: posting waits, the user's own albums don't.
        rig.backend.reset();
        QVERIFY(rig.setMode(""));
        rig.backend = std::make_unique<chitra::Backend>(rig.opts, new FakeFilePicker);
        QTRY_VERIFY(rig.backend->canSharedAlbums() && rig.backend->sharedAlbums().size() == 2 && rig.index("P1") >= 0);
        rig.select({"P1"});
        rig.picker()->open();
        QTRY_VERIFY(rig.picker()->asking());
        QCOMPARE(rig.picker()->albums().size(), 3);
        QCOMPARE(rig.picker()->postBlocked(), QString());
        QVERIFY(rig.setMode("shared_closed"));
        rig.backend->refreshNow();
        QTRY_COMPARE(rig.picker()->postBlocked(), QString("Connecting to iCloud…"));
        QCOMPARE(rig.picker()->blocked(), QString());
        rig.picker()->postTo("PARTY");
        QVERIFY(rig.picker()->asking());
        QTest::qWait(100);
        QVERIFY(rig.commands().isEmpty());
    }

    void pickedNewAlbumIsNotSentAgainWhenTheSidecarExits() {
        AlbumRig rig;
        QVERIFY(rig.start("create_exits"));
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums());
        rig.select({"P1"});
        rig.picker()->open();
        QTRY_VERIFY(rig.picker()->asking());
        rig.picker()->create("Cut");
        QTRY_COMPARE(rig.backend->errorMessage(), QString("iCloud didn’t confirm “Cut”. Check your albums before trying again."));
        QVERIFY(rig.picker()->idle());
        rig.backend->refreshNow();
        QTRY_VERIFY(rig.backend->canAlbums());
        QTest::qWait(100);
        QCOMPARE(rig.commands().size(), 1);
    }

    void albumPickerIsOnlyOfferedWherePhotosCanBeAdded() {
        const auto refuses = [](AlbumRig &rig, bool available) {
            const QVariantMap target = rig.backend->albumTarget();
            const bool offered = target.value("available").toBool(), enabled = target.value("enabled").toBool();
            rig.picker()->open();
            QTest::qWait(100);
            return offered == available && !enabled && rig.asked == 0 && rig.picker()->idle() && rig.commands().isEmpty();
        };
        {
            AlbumRig rig; // 501 photos more: too many for one change
            QVERIFY(rig.start({}, "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 500) "
                                  "INSERT INTO assets (source_id, asset_id, master_id, zone_name, capture_epoch_ms, local_day) "
                                  "SELECT 'icloud', 'm' || i, 'm' || i, 'PrimarySync', 1757000000000 - i, 20250904 FROM n;"));
            QTRY_COMPARE(rig.backend->totalCount(), 508);
            QTRY_VERIFY(rig.backend->canAlbums());
            rig.backend->selectAll();
            QVERIFY(rig.backend->albumTarget().value("tooMany").toBool());
            QCOMPARE(rig.backend->albumTarget().value("limit").toInt(), 500);
            QVERIFY(refuses(rig, true));

            // Nothing that iCloud's own library holds.
            rig.select({"upload|u1"});
            QVERIFY(refuses(rig, true));
            rig.backend->clearSelection();
            rig.backend->setFocusedIndex(rig.index("upload|u1"));
            QVERIFY(refuses(rig, false));
            // Nothing that can be added (hidden since it was read): one line, and no sheet.
            rig.select({"HID"});
            QVERIFY(execSql(rig.dbPath(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'HID';"));
            QVERIFY(rig.backend->albumTarget().value("enabled").toBool());
            rig.picker()->open();
            QTRY_COMPARE(rig.backend->errorMessage(), QString("These photos can’t be added to an album."));
            QVERIFY(rig.picker()->idle());

            rig.backend->openAlbum("icloud_shared", "SH1");
            QTRY_COMPARE(rig.shown(), QStringList{"SALB"});
            rig.backend->selectAll();
            QVERIFY(refuses(rig, false));
            rig.backend->setView("deleted");
            QTRY_COMPARE(rig.shown(), QStringList{"GONE"});
            rig.backend->selectAll();
            QVERIFY(refuses(rig, false));
            rig.backend->clearSelection();
            rig.backend->openViewer(0);
            QVERIFY(refuses(rig, false));
            rig.backend->closeViewer();
            rig.backend->openMap();
            QVERIFY(refuses(rig, false));
        }
        for (const bool writes : {false, true}) {
            AlbumRig rig; // writes off, or the libraries not open
            QVERIFY(rig.start("no_albums", {}, writes));
            QTRY_COMPARE(rig.backend->totalCount(), 7);
            QTRY_COMPARE(rig.backend->authState(), QString("authenticated"));
            rig.select({"P1"});
            QVERIFY(refuses(rig, false));
            rig.picker()->openNew();
            QVERIFY(rig.picker()->idle());
        }
    }

    // What the sheet asks about can go away while it is up. Nothing is sent then.
    void albumPickerEndsWithTheSession() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty());
        chitra::AlbumPicker *picker = rig.picker();
        const auto ask = [&] {
            rig.select({"P1"});
            picker->open();
            return QTest::qWaitFor([&] { return picker->asking(); });
        };
        // A moment without the libraries: it waits, and can't send.
        QVERIFY(ask());
        QCOMPARE(picker->blocked(), QString());
        QVERIFY(rig.setMode("libraries_closed"));
        rig.backend->refreshNow();
        QTRY_COMPARE(picker->blocked(), QString("Connecting to iCloud…"));
        picker->addTo("TRIP");
        picker->postTo("PARTY");
        picker->create("New");
        QVERIFY(picker->asking());
        // They can't be opened: over, with the reason.
        QVERIFY(rig.setMode("libraries_fail"));
        rig.backend->refreshNow();
        QTRY_VERIFY(picker->idle());
        QVERIFY(rig.backend->errorMessage().contains("isn’t connected"));

        rig.backend.reset();
        rig.setMode("");
        rig.backend = std::make_unique<chitra::Backend>(rig.opts, new FakeFilePicker);
        picker = rig.picker();
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty());
        QTRY_VERIFY(rig.index("P1") >= 0);
        // Quitting while it asks.
        QVERIFY(ask());
        rig.backend.reset();
        rig.backend = std::make_unique<chitra::Backend>(rig.opts, new FakeFilePicker);
        picker = rig.picker();
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty() && rig.index("P1") >= 0);
        // Another account's library takes this one's place.
        QVERIFY(ask());
        QVERIFY(rig.setMode("clear"));
        rig.backend->refreshNow();
        QTRY_VERIFY(picker->idle());
        QVERIFY(rig.backend->canAlbums()); // so it wasn't the connection that ended it
        // Signed out, naming a new album.
        picker->openNew();
        QVERIFY(picker->asking());
        rig.backend->signOut(false);
        QTRY_VERIFY(picker->idle());
        QTest::qWait(100);
        QVERIFY(rig.commands().isEmpty());
    }

    // One sheet and one write at a time, whoever asks: the other is told so, and nothing is sent twice.
    void albumPickerAndProposalTakeTurns() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty());
        chitra::AlbumPicker *picker = rig.picker();
        chitra::AlbumProposal *proposal = rig.backend->albumProposal();
        QList<QJsonObject> answers;
        const auto propose = [&] {
            proposal->propose("Theirs", {"P2"}, {}, [&](const QString &json) {
                answers << QJsonDocument::fromJson(json.toUtf8()).object();
            });
        };
        rig.select({"P1"});
        const auto refusedAsBusy = [&](int n) {
            return answers.size() == n && answers.last().value("outcome").toString() == "unavailable"
                && answers.last().value("reason").toString() == "busy" && proposal->idle();
        };
        picker->open();
        propose(); // while its photos are looked up
        QVERIFY(refusedAsBusy(1));
        QTRY_VERIFY(picker->asking());
        propose(); // while it asks
        QVERIFY(refusedAsBusy(2));
        picker->addTo("TRIP");
        propose(); // while it writes
        QVERIFY(refusedAsBusy(3));
        QTRY_VERIFY(picker->idle());

        propose();
        picker->open();
        picker->openNew();
        QVERIFY(picker->idle());
        QTRY_VERIFY(proposal->asking());
        picker->open();
        QVERIFY(picker->idle());
        proposal->create();
        picker->open();
        QVERIFY(picker->idle());
        QCOMPARE(rig.backend->noticeMessage(), QString("Still adding the last photos. Try again in a moment."));
        QTRY_COMPARE(answers.size(), 4);
        QCOMPARE(answers.last().value("outcome").toString(), QString("created"));
        picker->open(); // free again
        QTRY_VERIFY(picker->asking());
        picker->cancel();
        QStringList sent;
        for (const QJsonObject &c : rig.commands())
            sent << c.value("cmd").toString() + ' ' + AlbumRig::ids(c).join(',');
        QCOMPARE(sent, (QStringList{"album_add P1", "album_create ", "album_add P2"}));
    }

    // album_delete (v24): one command that names the album, and its answer, told apart by its id.
    void deleteAlbumSpeaksTheProtocol() {
        AlbumRig rig; // for its catalog and sidecar
        QVERIFY(rig.start());
        rig.backend.reset();
        QFile::remove(rig.dir.filePath("upload.commands"));
        chitra::CatalogDb db(rig.dbPath());
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, rig.opts.cacheDir);
        chitra::ICloudSource source(&db, &cache, rig.opts.sessionDir, rig.opts.syncExecutable, true);
        QSignalSpy deleted(&source, &chitra::ICloudSource::albumDeleted);
        QSignalSpy albums(&source, &chitra::ICloudSource::albumsChanged);
        QCOMPARE(source.deleteAlbum("TRIP"), 0); // no sidecar, so no capability
        source.start();
        QTRY_VERIFY(source.capabilities().albums);
        QCOMPARE(source.deleteAlbum({}), 0);
        const int first = source.deleteAlbum("TRIP");
        QVERIFY(first > 0);
        QTRY_COMPARE(deleted.size(), 1);
        QCOMPARE(deleted.at(0), (QVariantList{first, "TRIP", true, QString()}));
        QCOMPARE(albums.size(), 1); // told before the answer
        QVERIFY(rig.setMode("delete_fails:not_confirmed"));
        const int second = source.deleteAlbum("INNER");
        QVERIFY(second > first);
        QTRY_COMPARE(deleted.size(), 2);
        QCOMPARE(deleted.at(1), (QVariantList{second, "INNER", false, QString("not_confirmed")}));
        QCOMPARE(rig.commands(), (QList<QJsonObject>{
            {{"cmd", "album_delete"}, {"id", first}, {"album_id", "TRIP"}},
            {{"cmd", "album_delete"}, {"id", second}, {"album_id", "INNER"}}}));
        source.stop();
    }

    // #672: the album goes once iCloud has it deleted, its photos stay, and no way back leads to it.
    // #672: a photo that stays open in All Photos stops naming its album once that is deleted.
    void deletedAlbumLeavesTheInfoOfAPhotoStillShown() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty());
        rig.backend->openViewer(rig.index("P4"));
        chitra::InfoPanel *info = rig.backend->info();
        info->setOpen(true);
        QTRY_COMPARE(info->details().value("albums").toList().value(0).toMap().value("name").toString(), QString("Trip"));
        rig.backend->deleteAlbum("TRIP");
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Deleted “Trip”."));
        QVERIFY(rig.backend->viewerOpen());
        QCOMPARE(rig.backend->viewerAsset().value("assetId").toString(), QString("P4"));
        QTRY_VERIFY(!info->details().contains("albums"));
        QVERIFY(info->details().value("ready").toBool());
    }

    void deletedAlbumLeavesTheListItsViewAndTheHistory() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty());
        const auto listed = [&] {
            QStringList out;
            for (const QVariant &a : rig.backend->userAlbums())
                out << a.toMap().value("albumId").toString();
            out.sort();
            return out;
        };
        QCOMPARE(listed(), (QStringList{"FOLD", "INNER", "TRIP"}));

        // Not a folder, a Shared Album or one that isn't there.
        for (const char *id : {"FOLD", "SH1", "NONE", ""})
            rig.backend->deleteAlbum(id);
        QVERIFY(!rig.backend->deletingAlbum());

        rig.backend->setView("favorites");
        rig.backend->openAlbum("icloud", "TRIP");
        QTRY_COMPARE(rig.shown(), QStringList{"P4"});
        rig.backend->openAlbum("icloud", "INNER");
        rig.backend->goBack();
        QCOMPARE(rig.backend->activeAlbumId(), QString("TRIP"));
        QTRY_COMPARE(rig.shown(), QStringList{"P4"});
        rig.backend->openViewer(0);
        QVERIFY(rig.backend->viewerOpen());
        chitra::InfoPanel *info = rig.backend->info();
        info->setOpen(true);
        QTRY_COMPARE(info->details().value("albums").toList().value(0).toMap().value("name").toString(), QString("Trip"));

        QSignalSpy pending(rig.backend.get(), &chitra::Backend::deletingAlbumChanged);
        rig.backend->deleteAlbum("TRIP");
        QVERIFY(rig.backend->deletingAlbum());
        QCOMPARE(listed(), (QStringList{"FOLD", "INNER", "TRIP"})); // until iCloud confirms it
        rig.backend->deleteAlbum("INNER"); // one at a time
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Deleted “Trip”."));
        QVERIFY(!rig.backend->deletingAlbum());
        QCOMPARE(pending.size(), 2);
        QCOMPARE(listed(), (QStringList{"FOLD", "INNER"}));
        QCOMPARE(rig.backend->activeView(), QString("all"));
        QCOMPARE(rig.backend->activeAlbumId(), QString());
        QVERIFY(!rig.backend->viewerOpen());
        QTRY_COMPARE(rig.backend->totalCount(), 7); // P4 among them
        QVERIFY(rig.index("P4") >= 0);

        rig.backend->goBack(); // past the album
        QCOMPARE(rig.backend->activeView(), QString("favorites"));
        rig.backend->goForward();
        QCOMPARE(rig.backend->activeView(), QString("all"));
        QTest::qWait(100);
        QCOMPARE(listed(), (QStringList{"FOLD", "INNER"})); // the catalog says the same
        rig.backend->openViewer(rig.index("P4")); // Info no longer names the album it read before
        QTRY_VERIFY(info->details().value("ready").toBool());
        QVERIFY(!info->details().contains("albums"));
        rig.backend->closeViewer();

        // Nor does a list that was read before the deletion bring it back.
        QVERIFY(execSql(rig.dbPath(), "UPDATE albums SET is_deleted = 0 WHERE album_id = 'TRIP';"
                                      "UPDATE albums SET title = 'Inner 2' WHERE album_id = 'INNER';"));
        QVERIFY(rig.setMode("albums_updated"));
        rig.backend->refreshNow();
        const auto innerTitle = [&] {
            for (const QVariant &a : rig.backend->userAlbums())
                if (a.toMap().value("albumId").toString() == "INNER")
                    return a.toMap().value("title").toString();
            return QString();
        };
        QTRY_COMPARE(innerTitle(), QString("Inner 2"));
        QCOMPARE(listed(), (QStringList{"FOLD", "INNER"}));

        // Another view stays where it is.
        rig.backend->setView("favorites");
        rig.backend->deleteAlbum("INNER");
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Deleted “Inner 2”."));
        QCOMPARE(rig.backend->activeView(), QString("favorites"));
        QCOMPARE(rig.commands().size(), 2);
        QCOMPARE(rig.commands().at(0).value("cmd").toString(), QString("album_delete"));
        QCOMPARE(rig.commands().at(0).value("album_id").toString(), QString("TRIP"));
        QCOMPARE(rig.commands().at(1).value("album_id").toString(), QString("INNER"));
    }

    void albumThatWasNotDeletedStaysAndSaysWhy_data() {
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<bool>("signOut");
        QTest::addColumn<QString>("message");
        const QString failed = "Couldn’t delete “Trip”. Try again.";
        const QString check = "iCloud didn’t confirm deleting “Trip”. Check your albums before trying again.";
        QTest::newRow("failed") << QByteArray("delete_fails:album_delete_failed") << false << failed;
        QTest::newRow("busy") << QByteArray("delete_fails:write_busy") << false << failed;
        QTest::newRow("command-failed") << QByteArray("delete_raises") << false << failed;
        QTest::newRow("not-confirmed") << QByteArray("delete_fails:not_confirmed") << false << check;
        QTest::newRow("sidecar-stops") << QByteArray("delete_exits") << false << check;
        QTest::newRow("signed-out") << QByteArray("delete_silent") << true << check;
    }

    void albumThatWasNotDeletedStaysAndSaysWhy() {
        QFETCH(QByteArray, mode);
        QFETCH(bool, signOut);
        QFETCH(QString, message);
        AlbumRig rig;
        QVERIFY(rig.start(mode));
        QTRY_VERIFY(rig.backend->canAlbums() && rig.backend->userAlbums().size() == 3);
        rig.backend->openAlbum("icloud", "TRIP");
        QTRY_COMPARE(rig.shown(), QStringList{"P4"});
        rig.backend->deleteAlbum("TRIP");
        QVERIFY(rig.backend->deletingAlbum());
        if (signOut) {
            QTRY_COMPARE(rig.commands().size(), 1);
            rig.backend->signOut(false);
        }
        QTRY_COMPARE(rig.backend->errorMessage(), message);
        QVERIFY(!rig.backend->deletingAlbum());
        QTest::qWait(100);
        QCOMPARE(rig.backend->errorMessage(), message); // it is what stays on screen
        QCOMPARE(rig.commands().size(), 1);
        QCOMPARE(rig.backend->activeAlbumId(), QString("TRIP"));
        QCOMPARE(rig.shown(), QStringList{"P4"});
        QCOMPARE(rig.backend->userAlbums().size(), 3);
    }

    // The notice stays readable: iCloud takes titles far longer than the window is wide.
    void deletingAnAlbumShortensItsLongTitle() {
        for (const QByteArray &mode : {QByteArray("delete_fails:album_delete_failed"), QByteArray()}) {
            AlbumRig rig;
            QVERIFY(rig.start(mode, "UPDATE albums SET title = '" + QByteArray(500, 'x') + "' WHERE album_id = 'TRIP';"));
            QTRY_VERIFY(rig.backend->canAlbums() && rig.backend->userAlbums().size() == 3);
            rig.backend->deleteAlbum("TRIP");
            const QString title = QString(79, u'x') + u'…';
            QTRY_COMPARE(rig.backend->errorMessage() + rig.backend->noticeMessage(),
                         (mode.isEmpty() ? QString("Deleted “%1”.") : QString("Couldn’t delete “%1”. Try again.")).arg(title));
        }
    }

    // album_remove and shared_album_remove (v29): one command that names the album and its photos, each behind
    // its own capability, and an answer told apart by its id.
    void removingFromAnAlbumSpeaksTheProtocol() {
        RemovalRig rig; // for its catalog and sidecar
        QVERIFY(rig.start("no_shared"));
        rig.backend.reset();
        QFile::remove(rig.dir.filePath("upload.commands"));
        chitra::CatalogDb db(rig.dbPath());
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, rig.opts.cacheDir);
        chitra::ICloudSource source(&db, &cache, rig.opts.sessionDir, rig.opts.syncExecutable, true);
        using Failed = QMap<QString, QString>;
        struct Answer { int id; QStringList removed; Failed failed; QString code; };
        QList<Answer> answers;
        connect(&source, &chitra::ICloudSource::albumRemoved, &source,
                [&](int id, const QStringList &removed, const Failed &failed, const QString &code) {
                    answers.append({id, removed, failed, code});
                });
        QSignalSpy albums(&source, &chitra::ICloudSource::albumsChanged);
        QCOMPARE(source.removeFromAlbum("TRIP", {"P1"}), 0); // no sidecar, so no capability
        source.start();
        QTRY_VERIFY(source.capabilities().albums);
        QCOMPARE(source.removeFromSharedAlbum("SH1", {"S1"}), 0); // needs canSharedAlbums
        QCOMPARE(source.removeFromAlbum({}, {"P1"}), 0);
        QCOMPARE(source.removeFromAlbum("TRIP", {}), 0);
        QCOMPARE(source.removeFromAlbum("TRIP", QStringList(501, "P1")), 0);
        const int first = source.removeFromAlbum("TRIP", {"P2", "P1"});
        QVERIFY(first > 0);
        QTRY_COMPARE(answers.size(), 1);
        QCOMPARE(answers.at(0).id, first);
        QCOMPARE(answers.at(0).removed, (QStringList{"P2", "P1"}));
        QVERIFY(answers.at(0).failed.isEmpty() && answers.at(0).code.isEmpty());
        QCOMPARE(albums.size(), 1); // told before the answer
        source.stop();

        QVERIFY(rig.setMode("remove_fails:refused,not_yours"));
        source.start();
        QTRY_VERIFY(source.capabilities().sharedAlbums);
        const int second = source.removeFromSharedAlbum("SH1", {"S1", "S2", "S3"});
        QTRY_COMPARE(answers.size(), 2);
        QCOMPARE(answers.at(1).id, second);
        QCOMPARE(answers.at(1).removed, QStringList{"S1"});
        QCOMPARE(answers.at(1).failed, (Failed{{"S2", "refused"}, {"S3", "not_yours"}}));
        QCOMPARE(answers.at(1).code, QString("shared_album_remove_failed"));
        QCOMPARE(rig.commands(), (QList<QJsonObject>{
            {{"cmd", "album_remove"}, {"id", first}, {"album_id", "TRIP"}, {"asset_ids", QJsonArray{"P2", "P1"}}},
            {{"cmd", "shared_album_remove"}, {"id", second}, {"album_id", "SH1"}, {"asset_ids", QJsonArray{"S1", "S2", "S3"}}}}));
        source.stop();
    }

    // #33: the photos leave the view once iCloud confirms it, stay in the library, and Undo puts back exactly
    // those, in that album, once.
    void removedPhotosLeaveTheAlbumAndUndoPutsThemBack() {
        RemovalRig rig;
        QVERIFY(rig.startIn("TRIP", {"P1", "P2", "P3", "P4", "SLIB"}, "remove_holds"));
        chitra::AlbumRemoval *removal = rig.removal();
        rig.select({"P3", "P2"});
        rig.backend->setFocusedIndex(rig.index("P2"));
        QCOMPARE(rig.backend->removalTarget().value("count").toInt(), 2);
        removal->start();
        QVERIFY(removal->removing() && !removal->asking());
        // One at a time, and no other change to these photos meanwhile.
        for (const QVariantMap &target : {rig.backend->removalTarget(), rig.backend->albumTarget()})
            QVERIFY(target.value("available").toBool() && !target.value("enabled").toBool());
        removal->start();
        removal->removeFrom("TRIP", "Trip", {"P4"});
        QTRY_COMPARE(rig.commands().size(), 1);
        QTest::qWait(100);
        QCOMPARE(rig.shown(), (QStringList{"P1", "P2", "P3", "P4", "SLIB"})); // until iCloud confirms it
        QCOMPARE(rig.backend->selectedCount(), 2);
        rig.answer();
        const QString notice = "Removed 2 photos from “Trip”.";
        QTRY_COMPARE(rig.backend->noticeMessage(), notice);
        QTRY_COMPARE(rig.shown(), (QStringList{"P1", "P4", "SLIB"}));
        QCOMPARE(rig.backend->selectedCount(), 0);
        QCOMPARE(rig.focused(), QString("P4")); // the next that stays
        QCOMPARE(rig.sent(), QStringList{"album_remove TRIP P2,P3"});
        QVERIFY(rig.backend->database()->getAsset("icloud", "P2"));

        // The album is still open: it takes them back all the same.
        QVERIFY(removal->canUndo());
        removal->undo();
        QVERIFY(!removal->canUndo());
        removal->undo();
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Added 2 photos to “Trip”."));
        QTRY_COMPARE(rig.shown(), (QStringList{"P1", "P2", "P3", "P4", "SLIB"}));
        QTest::qWait(100);
        QCOMPARE(rig.sent(), (QStringList{"album_remove TRIP P2,P3", "album_add TRIP P2,P3"}));
        QVERIFY(!removal->canUndo());
    }

    // The user can be elsewhere before the answer comes: the notice and Undo are still about that album, and what
    // is selected there stays.
    void removalIsAboutTheAlbumItBeganIn() {
        RemovalRig rig;
        QVERIFY(rig.startIn("TRIP", {"P1", "P2", "P3", "P4", "SLIB"}, "remove_holds"));
        rig.select({"P1", "P2"});
        rig.removal()->start();
        rig.backend->openAlbum("icloud", "INNER");
        rig.backend->setView("all");
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        rig.select({"P1", "P3"});
        rig.backend->setFocusedIndex(rig.index("P1"));
        rig.answer();
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Removed 2 photos from “Trip”."));
        QTest::qWait(100);
        QCOMPARE(rig.backend->totalCount(), 7);
        QCOMPARE(rig.backend->selectedCount(), 2);
        QCOMPARE(rig.focused(), QString("P1"));
        rig.removal()->undo();
        QTRY_COMPARE(rig.sent(), (QStringList{"album_remove TRIP P1,P2", "album_add TRIP P1,P2"}));
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Added 2 photos to “Trip”."));
    }

    // Undo goes with its notice, and with what it needs.
    void undoOfARemovalEnds_data() {
        QTest::addColumn<QString>("by");
        for (const char *by : {"dismissed", "replaced", "error", "files-added", "albums-closed", "signed-out", "time"})
            QTest::newRow(by) << QString(by);
    }
    void undoOfARemovalEnds() {
        QFETCH(QString, by);
        RemovalRig rig;
        QVERIFY(rig.startIn("TRIP", {"P1", "P2", "P3", "P4", "SLIB"}));
        rig.backend->setFocusedIndex(rig.index("P2"));
        rig.removal()->start();
        QTRY_VERIFY(rig.removal()->canUndo());
        if (by == "dismissed") {
            rig.backend->clearNotice();
        } else if (by == "replaced") {
            rig.picker()->openNew();
            rig.picker()->create("Peaks");
            QVERIFY(!rig.removal()->canUndo());
        } else if (by == "error") {
            emit rig.backend->icloudSource()->errorOccurred("Something went wrong.");
        } else if (by == "albums-closed") {
            QVERIFY(rig.setMode("libraries_closed"));
            rig.backend->refreshNow();
        } else if (by == "signed-out") {
            rig.backend->signOut(false);
        } else if (by == "files-added") { // Ctrl+Z is about those now
            const QString file = rig.dir.filePath("new.jpg");
            QFile photo(file);
            QVERIFY(photo.open(QIODevice::WriteOnly) && photo.write(tinyJpeg()) > 0);
            photo.close();
            rig.backend->uploads()->addPaths({file});
            QTRY_VERIFY(!rig.backend->uploads()->undoText().isEmpty());
            QVERIFY(!rig.removal()->canUndo());
        }
        QTRY_VERIFY_WITH_TIMEOUT(!rig.removal()->canUndo(), 30000); // "time": by itself
        rig.removal()->undo();
        QTest::qWait(100);
        QCOMPARE(rig.sent().first(), QString("album_remove TRIP P2"));
        QVERIFY2(rig.sent().filter("album_add").isEmpty(), qPrintable(rig.sent().join('\n')));
    }

    // While photos are being posted nothing can be added to an album: the offer stays for another try.
    void undoOfARemovalWaitsForAPost() {
        RemovalRig rig;
        QVERIFY(rig.startIn("TRIP", {"P1", "P2", "P3", "P4", "SLIB"}, "add_holds"));
        rig.backend->setFocusedIndex(rig.index("P1"));
        QTRY_VERIFY(rig.backend->albumTarget().value("enabled").toBool());
        rig.picker()->open();
        QTRY_VERIFY(rig.picker()->asking());
        rig.picker()->postTo("PARTY");
        QTRY_VERIFY(rig.picker()->posting());
        rig.backend->setFocusedIndex(rig.index("P2"));
        rig.removal()->start();
        QTRY_VERIFY(rig.removal()->canUndo());
        rig.removal()->undo();
        QVERIFY(rig.removal()->canUndo());
        QCOMPARE(rig.backend->noticeMessage(), QString("Still adding the last photos. Try again in a moment."));
        QVERIFY2(rig.sent().filter("album_add TRIP").isEmpty(), qPrintable(rig.sent().join('\n')));
        rig.picker()->stopPosting();
    }

    void photosThatWereNotRemovedStayAndSaySo_data() {
        QTest::addColumn<bool>("shared");
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<int>("left");
        QTest::addColumn<QString>("message");
        const QString failed = "%1 couldn’t be removed from “%2”.";
        const QString check = "iCloud didn’t confirm removing %1 from “%2”. Check the album before trying again.";
        for (const bool shared : {false, true}) {
            const auto row = [&](const char *name, const QByteArray &mode, int left, const QString &message) {
                QTest::addRow("%s%s", shared ? "shared-" : "", name) << shared << mode << left
                    << message.arg(left == 1 ? "1 photos" : "3 photos", shared ? "Family" : "Trip");
            };
            row("refused", "remove_fails:refused,refused,refused", 3, failed);
            row("one-refused", "remove_fails:refused", 1, failed);
            row("one-not-confirmed", "remove_fails:not_confirmed", 1, check);
            row("some-of-each", "remove_fails:refused,not_confirmed,refused", 3, check);
            row("busy", "remove_turned_down:write_busy", 3, failed);
            row("album-gone", "remove_turned_down:album_unavailable", 3, failed);
            row("command-failed", "remove_raises", 3, failed);
            row("no-word", "remove_turned_down:", 3, check);
            row("sidecar-stops", "remove_exits", 3, check);
            row("signed-out", "remove_silent", 3, check);
        }
        QTest::newRow("shared-not-yours") << true << QByteArray("remove_fails:not_yours") << 1
            << failed.arg("1 photos", "Family");
    }
    void photosThatWereNotRemovedStayAndSaySo() {
        QFETCH(bool, shared);
        QFETCH(QByteArray, mode);
        QFETCH(int, left);
        QFETCH(QString, message);
        RemovalRig rig;
        if (shared)
            QVERIFY(rig.startIn("SH1", {"S1", "S2", "S3", "S4"}, mode));
        else
            QVERIFY(rig.startIn("TRIP", {"P1", "P2", "P3", "P4", "SLIB"}, mode));
        const QStringList before = rig.shown(), asked = before.mid(0, 3);
        rig.select(asked);
        rig.removal()->start();
        if (shared) {
            QTRY_VERIFY(rig.removal()->asking());
            rig.removal()->confirm();
        }
        QVERIFY(rig.removal()->removing());
        if (mode == "remove_silent") {
            QTRY_COMPARE(rig.sent().size(), 1);
            rig.backend->signOut(false);
        }
        QTRY_COMPARE(rig.backend->errorMessage(), message);
        QVERIFY(!rig.removal()->removing());
        const bool undoable = !shared && left == 1; // the two that did leave
        QTRY_COMPARE(rig.removal()->canUndo(), undoable);
        QTRY_COMPARE(rig.shown(), before.mid(left == 1 ? 2 : 0));
        QCOMPARE(rig.backend->selectedCount(), left); // to try again, or to look at
        QTest::qWait(100);
        QCOMPARE(rig.backend->errorMessage(), message); // it is what stays on screen
        QCOMPARE(rig.sent(), QStringList{QStringLiteral("%1 %2").arg(shared ? "shared_album_remove SH1" : "album_remove TRIP",
                                                                      asked.join(','))}); // and once
        if (undoable) {
            rig.removal()->undo();
            QTRY_COMPARE(rig.sent().last(), "album_add TRIP " + asked.mid(0, 2).join(','));
            QTRY_COMPARE(rig.shown(), before);
        }
    }

    // The viewer shows the next photo, and closes with the last one. All of them are still in the library, and
    // Back finds them there.
    void removingInTheViewerMovesOn() {
        RemovalRig rig;
        QVERIFY(rig.startIn("TRIP", {"P1", "P2", "P3", "P4", "SLIB"}));
        rig.backend->setView("all");
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        rig.backend->openViewer(rig.index("P3"));
        rig.backend->openAlbum("icloud", "TRIP");
        QTRY_COMPARE(rig.shown().size(), 5);
        rig.backend->openViewer(rig.index("P3"));
        const auto viewed = [&] { return rig.backend->viewerAsset().value("assetId").toString(); };
        for (const auto &[photo, next] : {std::pair{"P3", "P4"}, {"P4", "SLIB"}, {"SLIB", "P2"}, {"P2", "P1"}, {"P1", ""}}) {
            QCOMPARE(viewed(), QString(photo));
            QTRY_VERIFY(rig.backend->removalTarget().value("enabled").toBool());
            rig.removal()->start();
            QTRY_COMPARE(viewed(), QString(next));
            QTRY_VERIFY(!rig.removal()->removing());
        }
        QVERIFY(!rig.backend->viewerOpen());
        QCOMPARE(rig.backend->totalCount(), 0);
        QCOMPARE(rig.backend->activeAlbumId(), QString("TRIP"));
        QCOMPARE(rig.sent(), (QStringList{"album_remove TRIP P3", "album_remove TRIP P4", "album_remove TRIP SLIB",
                                          "album_remove TRIP P2", "album_remove TRIP P1"}));
        rig.backend->goBack();
        if (rig.backend->activeView() != "all")
            rig.backend->goBack();
        QCOMPARE(rig.backend->activeView(), QString("all"));
        QTRY_COMPARE(rig.backend->totalCount(), 7);
        for (const char *id : {"P1", "P2", "P3", "P4", "SLIB"})
            QVERIFY(rig.index(id) >= 0);
    }

    // #669: only the posts the user may remove are asked about and sent.
    void onlyTheUsersOwnPostsAreRemoved() {
        RemovalRig rig;
        QVERIFY(rig.startIn("SH1", {"S1", "S2", "S3", "S4"}));
        chitra::AlbumRemoval *removal = rig.removal();
        const auto ask = [&](const QStringList &ids) {
            rig.select(ids);
            removal->start();
            return QTest::qWaitFor([&] { return !removal->checking(); });
        };
        // Someone else's: no question.
        QVERIFY(execSql(rig.dbPath(), "UPDATE album_assets SET can_remove = 0 WHERE asset_id IN ('S2', 'S4');"));
        QVERIFY(ask({"S4", "S2"}));
        QVERIFY(!removal->asking());
        QCOMPARE(rig.backend->noticeMessage(), QString("You can only remove photos you posted."));
        // Some: those that can go are counted, and nothing is sent before the user agrees.
        QVERIFY(ask({"S1", "S2", "S3", "S4"}));
        QVERIFY(removal->asking());
        QCOMPARE(removal->count(), 2);
        QCOMPARE(removal->leftOut(), 2);
        QCOMPARE(removal->title(), QString("Family"));
        removal->cancel();
        removal->confirm();
        QVERIFY(!removal->asking() && !removal->removing());
        QTest::qWait(100);
        QVERIFY(rig.sent().isEmpty());
        QCOMPARE(rig.backend->selectedCount(), 4);

        QVERIFY(ask({"S1", "S2", "S3", "S4"}));
        removal->confirm();
        removal->confirm(); // a second press
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Removed 2 photos from “Family”."));
        QTRY_COMPARE(rig.shown(), (QStringList{"S2", "S4"}));
        QVERIFY(!removal->canUndo());
        QCOMPARE(rig.backend->selectedCount(), 0);
        QCOMPARE(rig.sent(), QStringList{"shared_album_remove SH1 S1,S3"});
    }

    // What the user selects while the posts are looked up isn't what is removed, and stays selected.
    void aSelectionMadeWhilePostsAreLookedUpStays() {
        RemovalRig rig;
        QVERIFY(rig.startIn("SH1", {"S1", "S2", "S3", "S4"}));
        rig.select({"S1", "S2"});
        rig.removal()->start();
        QVERIFY(rig.removal()->checking());
        rig.select({"S3", "S4"});
        QTRY_VERIFY(rig.removal()->asking());
        rig.removal()->confirm();
        QTRY_COMPARE(rig.shown(), (QStringList{"S3", "S4"}));
        QCOMPARE(rig.sent(), QStringList{"shared_album_remove SH1 S1,S2"});
        QCOMPARE(rig.backend->selectedCount(), 2);
    }

    // The question ends with what it is about.
    void removingPostsEndsWithTheirAlbumOrTheConnection() {
        RemovalRig rig;
        QVERIFY(rig.startIn("SH1", {"S1", "S2", "S3", "S4"}));
        const auto ask = [&] {
            rig.backend->setFocusedIndex(0);
            rig.removal()->start();
            return QTest::qWaitFor([&] { return rig.removal()->asking(); });
        };
        const auto sync = [&](const char *mode) {
            QVERIFY(rig.setMode(mode));
            rig.backend->refreshNow();
        };
        QVERIFY(ask());
        QVERIFY(execSql(rig.dbPath(), "UPDATE albums SET title = 'Trip 2' WHERE album_id = 'TRIP';"));
        sync("albums_updated"); // something else changed
        QTRY_VERIFY(rig.backend->userAlbums().last().toMap().value("title").toString() == "Trip 2"
                    || rig.backend->userAlbums().first().toMap().value("title").toString() == "Trip 2");
        QVERIFY(rig.removal()->asking());
        sync("shared_closed");
        QTRY_VERIFY(!rig.removal()->asking());
        QVERIFY(!rig.backend->removalTarget().value("available").toBool());

        rig.backend.reset();
        QVERIFY(rig.setMode(""));
        rig.backend = std::make_unique<chitra::Backend>(rig.opts, new FakeFilePicker);
        QTRY_VERIFY(rig.backend->canSharedAlbums() && rig.backend->sharedAlbums().size() == 2);
        rig.backend->openAlbum("icloud_shared", "SH1");
        QTRY_COMPARE(rig.shown().size(), 4);
        QVERIFY(ask());
        // An album of the library with its ID, listed before it, isn't it.
        const qsizetype albums = rig.backend->userAlbums().size();
        QVERIFY(execSql(rig.dbPath(), "INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id) VALUES "
                                      "('icloud', 'SH1', 'PrimarySync', 'album', 'A', '');"));
        sync("albums_updated");
        QTRY_COMPARE(rig.backend->userAlbums().size(), albums + 1);
        QVERIFY(rig.removal()->asking());
        QVERIFY(execSql(rig.dbPath(), "UPDATE albums SET is_deleted = 1 WHERE album_id = 'SH1';"));
        sync("albums_updated");
        QTRY_VERIFY(!rig.removal()->asking());
        QTest::qWait(100);
        QVERIFY(rig.sent().isEmpty());
    }

    void removingIsOnlyOfferedInAnAlbum() {
        const auto refuses = [](RemovalRig &rig, bool available) {
            const QVariantMap target = rig.backend->removalTarget();
            rig.removal()->start();
            QTest::qWait(50);
            return target.value("available").toBool() == available && !target.value("enabled").toBool()
                && !rig.removal()->removing() && !rig.removal()->asking() && rig.sent().isEmpty();
        };
        {
            RemovalRig rig;
            QVERIFY(rig.startIn("TRIP", {"P1", "P2", "P3", "P4", "SLIB"}));
            rig.backend->setGridGranularity("months"); // cards: nobody sees the focused photo
            QVERIFY(refuses(rig, false));
            rig.backend->setGridGranularity("days");
            rig.backend->setView("all");
            QTRY_COMPARE(rig.backend->totalCount(), 7);
            rig.select({"P1"});
            QVERIFY(refuses(rig, false));
            rig.backend->setView("favorites");
            QVERIFY(refuses(rig, false));
            rig.backend->showSource("icloud_shared");
            QTRY_VERIFY(rig.backend->totalCount() > 0);
            rig.backend->selectAll();
            QVERIFY(refuses(rig, false));
            rig.backend->openMap();
            QVERIFY(refuses(rig, false));
            // The user's last change to an album comes first.
            rig.backend->openAlbum("icloud", "TRIP");
            QTRY_COMPARE(rig.shown(), (QStringList{"P1", "P2", "P3", "P4", "SLIB"}));
            rig.select({"P1"});
            rig.picker()->open();
            QVERIFY(!rig.picker()->idle());
            rig.removal()->start();
            QVERIFY(!rig.removal()->removing());
            QCOMPARE(rig.backend->noticeMessage(), QString("Still saving your last change. Try again in a moment."));
        }
        {
            RemovalRig rig; // too many for one change
            QVERIFY(rig.start({}, "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 500) "
                                  "INSERT INTO assets (source_id, asset_id, master_id, zone_name, capture_epoch_ms, local_day) "
                                  "SELECT 'icloud', 'm' || i, 'm' || i, 'PrimarySync', 1757000000000 - i, 20250904 FROM n;"
                                  "INSERT INTO album_assets (source_id, album_id, asset_id) "
                                  "SELECT 'icloud', 'TRIP', asset_id FROM assets WHERE asset_id LIKE 'm%';"));
            QTRY_VERIFY(rig.backend->canAlbums());
            rig.backend->openAlbum("icloud", "TRIP");
            QTRY_COMPARE(rig.backend->totalCount(), 506);
            rig.backend->selectAll();
            QVERIFY(rig.backend->removalTarget().value("tooMany").toBool());
            QVERIFY(refuses(rig, true));
        }
        for (const auto &[mode, album, writes] : {std::tuple{"no_albums", "TRIP", true}, {"", "TRIP", false},
                                                  {"no_shared", "SH1", true}}) {
            RemovalRig rig;
            QVERIFY(rig.start(mode, {}, writes));
            QTRY_COMPARE(rig.backend->authState(), QString("authenticated"));
            rig.backend->openAlbum(QLatin1String(album) == "TRIP" ? "icloud" : "icloud_shared", album);
            QTRY_VERIFY(rig.shown().size() >= 4);
            rig.backend->selectAll();
            QTest::qWait(100);
            QVERIFY(refuses(rig, false));
        }
    }

    // Dragged from a Shared Album, posts are still no photos of the library.
    void postsAreNotPhotosOfTheLibrary() {
        RemovalRig rig;
        QVERIFY(rig.startIn("SH1", {"S1", "S2", "S3", "S4"}));
        rig.backend->selectAll();
        for (const QVariantMap &target : {rig.backend->albumTarget(), rig.backend->deleteTarget(), rig.backend->favoriteTarget()})
            QVERIFY(!target.value("available").toBool() && target.value("count").toInt() == 0);
        QCOMPARE(rig.backend->removalTarget().value("count").toInt(), 4);
        rig.picker()->open();
        QVERIFY(rig.picker()->idle());
    }

    void albumTitlesAreOneLine() {
        for (const char16_t c : {u'\n', u'\r', u'\t', u'\v', u'\f', u'\x1b', u'\x7f', u'\x85', u'\x9b', u'\u2028', u'\u2029'})
            QVERIFY2(!chitra::AlbumProposal::titleProblem(QStringLiteral("a") + QChar(c) + QStringLiteral("b")).isEmpty(),
                     qPrintable(QString::number(c, 16)));
        for (const char16_t *title : {u"Alps & <b>", u"夏の旅", u"رحلة", u"Zoë’s 🎂", u"a\u00a0b"})
            QCOMPARE(chitra::AlbumProposal::titleProblem(QString::fromUtf16(title)), QString());
    }

    // With writes off the refusal still names the photos it doesn't know, and config.toml only
    // when that is where they were turned off.
    void albumProposalWithWritesOffIsRefused() {
        const QByteArray saved = qgetenv("CHITRA_ICLOUD_WRITES");
        const auto restore = qScopeGuard([&] {
            saved.isNull() ? qunsetenv("CHITRA_ICLOUD_WRITES") : qputenv("CHITRA_ICLOUD_WRITES", saved);
        });
        for (const bool byEnvironment : {false, true}) {
            byEnvironment ? qputenv("CHITRA_ICLOUD_WRITES", "0") : qunsetenv("CHITRA_ICLOUD_WRITES");
            QTemporaryDir dir;
            auto opts = backendOptions(dir);
            QVERIFY(QDir().mkpath(opts.dataDir));
            const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
            {
                chitra::CatalogDb db(dbPath);
                QVERIFY(db.open());
            }
            QVERIFY(execSql(dbPath,
                            "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos');"
                            "INSERT INTO assets (source_id, asset_id, master_id, zone_name, capture_epoch_ms, local_day)"
                            " VALUES ('icloud', 'P1', 'P1', 'PrimarySync', 1757678400000, 20250912);"));
            QVERIFY(writeConfig(opts, byEnvironment ? "" : "[icloud]\nwrites = false\n"));
            chitra::Backend backend(opts, new FakeFilePicker);
            QJsonObject answer;
            backend.albumProposal()->propose("Trip", {"P1", "nope"}, {}, [&answer](const QString &json) {
                answer = QJsonDocument::fromJson(json.toUtf8()).object();
            });
            QTRY_COMPARE(answer.value("reason").toString(), QString("writes_off"));
            QCOMPARE(answer.value("outcome").toString(), QString("unavailable"));
            QVERIFY(!backend.albumProposal()->asking());
            QCOMPARE(answer.value("skipped").toArray(),
                     (QJsonArray{QJsonObject{{"id", "nope"}, {"reason", "no photo with this id"}}}));
            QCOMPARE(answer.value("message").toString(),
                     byEnvironment ? QString("iCloud writes are turned off")
                                   : QString("iCloud writes are turned off in config.toml"));
        }
    }

    // iCloud; shared albums and folders say why they can't take photos, and nothing is sent.
    void uploadsGoIntoAnAlbumAndSharedAlbumsSayWhy() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
        }
        QVERIFY(execSql(dbPath,
                        "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
                        " ('icloud-shared', 'icloud_shared', 'Shared');"
                        "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES"
                        " ('icloud', 'TRIP', 'PrimarySync', 'album', 'Trip'),"
                        " ('icloud', 'FOLD', 'PrimarySync', 'folder', 'Travel'),"
                        " ('icloud-shared', 'SH1', '', 'shared', 'Family');"));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        const QString files = dir.filePath("files");
        QVERIFY(QDir().mkpath(files));
        for (const char *name : {"a.jpg", "b.jpg", "c.jpg"})
            QVERIFY(write(files + "/" + name, tinyJpeg()));
        const auto uploadCommands = [&] {
            QList<QJsonObject> out;
            for (const QByteArray &line : readFile(script.left(script.size() - 3) + ".commands").split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("cmd").toString() == "upload")
                    out << o;
            }
            return out;
        };
        const auto shownIds = [](chitra::Backend &b) {
            QStringList ids;
            for (int i = 0; i < b.totalCount(); ++i)
                ids << b.rowModel()->assetAt(i).value("assetId").toString();
            return ids;
        };

        chitra::Backend backend(opts, new FakeFilePicker);
        chitra::UploadController *uploads = backend.uploads();
        QTRY_VERIFY(backend.canUpload() && backend.canAlbums());
        QTRY_VERIFY(!backend.userAlbums().isEmpty());
        backend.openAlbum("icloud", "TRIP");
        QTRY_COMPARE(backend.activeAlbumId(), QString("TRIP"));

        uploads->addPaths({files + "/a.jpg"}, "TRIP");
        QTRY_VERIFY2(!uploads->undoText().isEmpty(), qPrintable(backend.errorMessage()));
        QVERIFY2(uploads->undoText().endsWith("to “Trip”"), qPrintable(uploads->undoText()));
        QCOMPARE(uploadCommands().last().value("album_id").toString(), QString("TRIP"));
        QTRY_COMPARE(shownIds(backend).size(), 1); // the placeholder shows in the album
        QVERIFY(shownIds(backend).first().startsWith('u'));

        // The next batch goes to the Library and lets the first one go: a.jpg joins the album.
        uploads->addPaths({files + "/b.jpg"});
        QTRY_COMPARE(shownIds(backend), QStringList({"A_a"}));
        QVERIFY(!uploadCommands().last().contains("album_id"));

        // A Shared Album that takes no posts and folders refuse with the reason and send nothing.
        const int sent = uploadCommands().size();
        uploads->addPaths({files + "/c.jpg"}, "SH1");
        QTRY_COMPARE(backend.errorMessage(), QString("This Shared Album doesn’t take photos from Chitra."));
        uploads->addPaths({files + "/c.jpg"}, "FOLD");
        QTRY_VERIFY2(backend.errorMessage().contains("Folders hold albums"), qPrintable(backend.errorMessage()));
        uploads->importFiles("SH1");
        QTest::qWait(50);
        QCOMPARE(uploadCommands().size(), sent);
    }

    // #670 (Q74): files dropped on a Shared Album upload to the library, which keeps them at full quality,
    // and the sidecar then posts each to the album. Other people see a post, so it always asks first, with
    // no Undo window; Cancel sends nothing. The sidecar's answers say how the posts went, as for the sheet's.
    void filesForASharedAlbumAskThenUploadAndPost() {
        AlbumRig rig;
        QVERIFY(rig.start("post_holds"));
        chitra::Backend &backend = *rig.backend;
        chitra::UploadController *uploads = backend.uploads();
        chitra::AlbumPicker *picker = rig.picker();
        QTRY_VERIFY(backend.canUpload() && backend.canSharedAlbums() && backend.sharedAlbums().size() == 2);
        QVERIFY(backend.canPostFiles()); // the sidecar's hello said it posts them
        const QString files = rig.dir.filePath("files");
        QVERIFY(QDir().mkpath(files));
        for (const char *name : {"a.jpg", "b.jpg"})
            QVERIFY(write(files + "/" + name, tinyJpeg()));
        const auto uploadsSent = [&] {
            QList<QJsonObject> out;
            for (const QJsonObject &c : rig.commands())
                if (c.value("cmd").toString() == "upload")
                    out << c;
            return out;
        };

        // One file asks too, and Cancel sends nothing.
        uploads->addPaths({files + "/a.jpg"}, "PARTY");
        QTRY_COMPARE(uploads->confirmText(), QString("Post 1 files to “Party”?"));
        QVERIFY(uploads->confirmPost());
        QVERIFY(uploads->undoText().isEmpty());
        uploads->confirm(false);
        QVERIFY(uploads->confirmText().isEmpty() && !uploads->confirmPost());
        QTest::qWait(100);
        QVERIFY(uploadsSent().isEmpty());

        // Post: one upload, to the library and for the album.
        uploads->addPaths({files + "/a.jpg", files + "/b.jpg"}, "PARTY");
        QTRY_COMPARE(uploads->confirmText(), QString("Post 2 files to “Party”?"));
        uploads->confirm(true);
        QTRY_COMPARE(uploadsSent().size(), 1);
        const QJsonObject sent = uploadsSent().first();
        QCOMPARE(sent.value("post_album_id").toString(), QString("PARTY"));
        QVERIFY(!sent.contains("album_id"));
        QCOMPARE(sent.value("hold").toBool(true), false);
        QCOMPARE(sent.value("files").toArray().size(), 2);
        QVERIFY(uploads->undoText().isEmpty());

        // While the sidecar posts them, the iCloud menu says so, with nothing to stop.
        QTRY_VERIFY(picker->posting());
        QVERIFY(picker->postingUploads() && picker->idle());
        QCOMPARE(picker->postDone(), 1);
        QCOMPARE(picker->postTotal(), 2);
        QCOMPARE(picker->postTitle(), QString("Party"));
        QVERIFY(rig.setMode(""));
        backend.refreshNow();
        QTRY_VERIFY(!picker->posting());
        QVERIFY(!picker->postingUploads() && picker->postTitle().isEmpty());
        QTRY_VERIFY2(rig.said.contains("Posted 2 photos to “Party”."), qPrintable(rig.said.join('|')));
        QTRY_COMPARE(rig.shown().filter(QRegularExpression("^A_[ab]$")).size(), 2); // and in the library

        // What wasn't posted is said as after the sheet's posts.
        QVERIFY(rig.setMode("post_fails:not_confirmed"));
        uploads->addPaths({files + "/a.jpg", files + "/b.jpg"}, "PARTY");
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_COMPARE(backend.errorMessage(),
                     QString("iCloud didn’t confirm posting 1 photos to “Party”. Check the album before trying again."));
        QVERIFY(!picker->posting());

        // A Shared Album that takes no posts, or none while posting is off, refuses and sends nothing.
        uploads->addPaths({files + "/a.jpg"}, "SH1");
        QTRY_COMPARE(backend.errorMessage(), QString("This Shared Album doesn’t take photos from Chitra."));
        QVERIFY(rig.setMode("shared_closed"));
        backend.refreshNow();
        QTRY_VERIFY(!backend.canSharedAlbums());
        QVERIFY(backend.canUpload());
        uploads->addPaths({files + "/a.jpg"}, "PARTY");
        QTRY_COMPARE(backend.errorMessage(), QString("Can’t add to albums right now"));
        uploads->paste("PARTY");
        QTest::qWait(100);
        QVERIFY(uploads->confirmText().isEmpty());
        QCOMPARE(uploadsSent().size(), 2);
    }

    // An album of the library can have a Shared Album's ID: a drop on the shared one is still asked about and posted.
    void aSharedAlbumWithAnAlbumsIdIsPostedTo() {
        AlbumRig rig;
        QVERIFY(rig.start({}, "INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id) VALUES "
                              "('icloud', 'PARTY', 'PrimarySync', 'album', 'A', '');"));
        QTRY_VERIFY(rig.backend->canPostFiles() && rig.backend->sharedAlbums().size() == 2);
        const QString file = rig.dir.filePath("a.jpg");
        QVERIFY(write(file, tinyJpeg()));
        rig.backend->uploads()->addPaths({file}, "PARTY");
        QTRY_VERIFY(!rig.backend->uploads()->confirmText().isEmpty() || !rig.backend->uploads()->undoText().isEmpty());
        QVERIFY(rig.backend->uploads()->confirmPost());
    }

    // #670: of a drop that iCloud takes only some of, the line names a file it refused, which the user
    // knows, and counts the others; the rest are posted.
    void aDropWhosePostsPartlyFailNamesTheFiles() {
        AlbumRig rig;
        QVERIFY(rig.start("post_fails:refused"));
        chitra::Backend &backend = *rig.backend;
        QTRY_VERIFY(backend.canPostFiles() && backend.sharedAlbums().size() == 2);
        const QString files = rig.dir.filePath("files");
        QVERIFY(QDir().mkpath(files));
        QStringList paths;
        for (const char *name : {"a.jpg", "b.jpg", "c.jpg"}) {
            paths << files + "/" + name;
            QVERIFY(write(paths.last(), tinyJpeg()));
        }
        backend.uploads()->addPaths(paths, "PARTY");
        QTRY_VERIFY(backend.uploads()->confirmPost());
        backend.uploads()->confirm(true);
        QTRY_COMPARE(backend.errorMessage(), QString("c.jpg couldn’t be posted to “Party”."));
        QVERIFY2(!rig.said.filter("Posted").size(), qPrintable(rig.said.join('|')));

        QVERIFY(rig.setMode("post_fails:refused,no_file"));
        backend.uploads()->addPaths(paths, "PARTY");
        QTRY_VERIFY(backend.uploads()->confirmPost());
        backend.uploads()->confirm(true);
        QTRY_COMPARE(backend.errorMessage(), QString("b.jpg and 1 others couldn’t be posted to “Party”."));
        QVERIFY(!rig.picker()->posting());

        // A file's name may hold line breaks: it is said on one line, as an album's title is.
        QVERIFY(rig.setMode("post_fails:refused"));
        paths.last() = files + QStringLiteral("/c\u2028d\ne.jpg");
        QVERIFY(write(paths.last(), tinyJpeg()));
        backend.uploads()->addPaths(paths, "PARTY");
        QTRY_VERIFY(backend.uploads()->confirmPost());
        backend.uploads()->confirm(true);
        QTRY_COMPARE(backend.errorMessage(), QString("c d e.jpg couldn’t be posted to “Party”."));
    }

    // An app newer than the sidecar it talks to (one still running from before an update): that one would
    // upload files dropped on a Shared Album and post none. Without its word in hello, the album takes none.
    void filesForASharedAlbumNeedASidecarThatPostsThem() {
        AlbumRig rig;
        QVERIFY(rig.start("old_server"));
        chitra::Backend &backend = *rig.backend;
        QTRY_VERIFY(backend.canUpload() && backend.canSharedAlbums() && backend.sharedAlbums().size() == 2);
        QVERIFY(!backend.canPostFiles());
        const QString file = rig.dir.filePath("a.jpg");
        QVERIFY(write(file, tinyJpeg()));
        backend.uploads()->addPaths({file}, "PARTY");
        QTRY_COMPARE(backend.errorMessage(), QString("Can’t add to albums right now"));
        QVERIFY(backend.uploads()->confirmText().isEmpty());
        QCOMPARE(backend.icloudSource()->upload(QJsonArray{QJsonObject{{"path", file}}}, false, "PARTY", true), 0);
        backend.uploads()->addPaths({file}, "TRIP"); // the user's own albums still take them
        QTRY_VERIFY2(!backend.uploads()->undoText().isEmpty(), qPrintable(backend.errorMessage()));
        QTest::qWait(50);
        const QList<QJsonObject> sent = rig.commands();
        QCOMPARE(sent.size(), 1);
        QCOMPARE(sent.first().value("album_id").toString(), QString("TRIP"));
        QVERIFY(!sent.first().contains("post_album_id"));
    }

    // Files dropped on a Shared Album with a title too long for the window: the question shortens it, so
    // that Post and Cancel stay in a window of the smallest size.
    void aLongSharedAlbumTitleIsShortenedInThePostQuestion() {
        AlbumRig rig;
        QVERIFY(rig.start({}, "UPDATE albums SET title = '" + QByteArray(500, 'x') + "' WHERE album_id = 'PARTY';"));
        chitra::Backend &backend = *rig.backend;
        QTRY_VERIFY(backend.canPostFiles() && backend.sharedAlbums().size() == 2);
        const QString file = rig.dir.filePath("a.jpg");
        QVERIFY(write(file, tinyJpeg()));
        backend.uploads()->addPaths({file}, "PARTY");
        QTRY_COMPARE(backend.uploads()->confirmText(),
                     QString("Post 1 files to “%1”?").arg(QString(79, 'x') + QChar(0x2026)));
        backend.uploads()->confirm(false);
    }

    // A title can hold line and paragraph separators, newlines and tabs: what is said of the album is one
    // line, so that the question can't grow past a window of the smallest size.
    void aTitleOfLineBreaksIsSaidOnOneLine() {
        const QString breaks = QString(QChar(0x2028)).repeated(40) + QChar(0x2029) + "\n\t \r";
        QCOMPARE(chitra::shortAlbumTitle("Party" + breaks + "Time" + breaks), QString("Party Time"));
        QCOMPARE(chitra::shortAlbumTitle(breaks.repeated(20)), QString());
        const QString cut = chitra::shortAlbumTitle((QString("ab") + QChar(0x2028)).repeated(100));
        QCOMPARE(cut, QString("ab ").repeated(26) + "a" + QChar(0x2026));

        AlbumRig rig;
        QVERIFY(rig.start({}, "UPDATE albums SET title = 'Party' || char(8232, 8233, 10, 9) || 'Time' WHERE album_id = 'PARTY';"));
        chitra::Backend &backend = *rig.backend;
        QTRY_VERIFY(backend.canPostFiles() && backend.sharedAlbums().size() == 2);
        const QString file = rig.dir.filePath("a.jpg");
        QVERIFY(write(file, tinyJpeg()));
        backend.uploads()->addPaths({file}, "PARTY");
        QTRY_COMPARE(backend.uploads()->confirmText(), QString("Post 1 files to “Party Time”?"));
        backend.uploads()->confirm(false);
    }

    // The sidecar ends while it posts dropped files: some may be in the album, which the user is told to
    // check, as after the sheet's own post, and not overwritten by what is said of the sidecar's end.
    void uploadPostsCutShortSayToCheckTheAlbum() {
        AlbumRig rig;
        QVERIFY(rig.start("post_holds"));
        chitra::Backend &backend = *rig.backend;
        QTRY_VERIFY(backend.canPostFiles() && backend.sharedAlbums().size() == 2);
        const QString files = rig.dir.filePath("files");
        QVERIFY(QDir().mkpath(files));
        for (const char *name : {"a.jpg", "b.jpg"})
            QVERIFY(write(files + "/" + name, tinyJpeg()));
        backend.uploads()->addPaths({files + "/a.jpg", files + "/b.jpg"}, "PARTY");
        QTRY_VERIFY(backend.uploads()->confirmPost());
        backend.uploads()->confirm(true);
        QTRY_VERIFY(rig.picker()->postingUploads());
        QVERIFY(rig.setMode("exit"));
        backend.refreshNow();
        QTRY_VERIFY(!rig.picker()->posting());
        const QString check("iCloud didn’t confirm posting 2 photos to “Party”. Check the album before trying again.");
        QTRY_COMPARE(backend.errorMessage(), check);
        QTest::qWait(100);
        QCOMPARE(backend.errorMessage(), check);
    }

    // More than 500 dropped files are posted in batches, each answered on its own: a later batch's
    // success leaves an earlier one's failures said, with the photos of both counted.
    void uploadPostBatchesKeepAnEarlierFailureSaid() {
        AlbumRig rig;
        QVERIFY(rig.start("post_batches"));
        chitra::Backend &backend = *rig.backend;
        QTRY_VERIFY(backend.canPostFiles() && backend.sharedAlbums().size() == 2);
        const QString files = rig.dir.filePath("files");
        QVERIFY(QDir().mkpath(files));
        for (const char *name : {"a.jpg", "b.jpg", "c.jpg"})
            QVERIFY(write(files + "/" + name, tinyJpeg()));
        backend.uploads()->addPaths({files + "/a.jpg", files + "/b.jpg", files + "/c.jpg"}, "PARTY");
        QTRY_VERIFY(backend.uploads()->confirmPost());
        backend.uploads()->confirm(true);
        const QString failed("b.jpg couldn’t be posted to “Party”.");
        QTRY_COMPARE(rig.said.count(failed), 2); // after each batch
        QTest::qWait(100);
        QVERIFY2(!rig.said.filter("Posted").size(), qPrintable(rig.said.join('|')));
        QCOMPARE(backend.errorMessage(), failed);
        QVERIFY(!rig.picker()->posting());

        // A new drop is a run of its own.
        QVERIFY(rig.setMode(""));
        backend.uploads()->addPaths({files + "/a.jpg"}, "PARTY");
        QTRY_VERIFY(backend.uploads()->confirmPost());
        backend.uploads()->confirm(true);
        QTRY_COMPARE(backend.noticeMessage(), QString("Posted 1 photos to “Party”."));
    }

    // A photo an earlier batch left waiting that a later batch settles is no longer counted as waiting:
    // the album was full for it, which is said, and once.
    void uploadPostSettledAfterWaitingIsNotWaitingAnyMore() {
        AlbumRig rig;
        QVERIFY(rig.start("post_full"));
        chitra::Backend &backend = *rig.backend;
        QTRY_VERIFY(backend.canPostFiles() && backend.sharedAlbums().size() == 2);
        const QString files = rig.dir.filePath("files");
        QVERIFY(QDir().mkpath(files));
        for (const char *name : {"a.jpg", "b.jpg", "c.jpg"})
            QVERIFY(write(files + "/" + name, tinyJpeg()));
        backend.uploads()->addPaths({files + "/a.jpg", files + "/b.jpg", files + "/c.jpg"}, "PARTY");
        QTRY_VERIFY(backend.uploads()->confirmPost());
        backend.uploads()->confirm(true);
        QTRY_COMPARE(backend.errorMessage(), QString("“Party” is full: 1 photos weren’t posted."));
        QVERIFY2(!rig.said.filter("later").size(), qPrintable(rig.said.join('|')));
        QVERIFY(!rig.picker()->posting());
    }

    // A later pass for the same album, which no new drop asked for (a sync's), is said on its own: the
    // first pass's last answer ended what the app adds up, so its refusal isn't said again.
    void uploadPostLaterPassIsSaidOnItsOwn() {
        AlbumRig rig;
        QVERIFY(rig.start("post_again"));
        chitra::Backend &backend = *rig.backend;
        QTRY_VERIFY(backend.canPostFiles() && backend.sharedAlbums().size() == 2);
        const QString files = rig.dir.filePath("files");
        QVERIFY(QDir().mkpath(files));
        for (const char *name : {"a.jpg", "b.jpg"})
            QVERIFY(write(files + "/" + name, tinyJpeg()));
        backend.uploads()->addPaths({files + "/a.jpg", files + "/b.jpg"}, "PARTY");
        QTRY_VERIFY(backend.uploads()->confirmPost());
        backend.uploads()->confirm(true);
        const QString refused("a.jpg couldn’t be posted to “Party”.");
        QTRY_COMPARE(backend.errorMessage(), refused);
        QVERIFY(!rig.picker()->posting());

        backend.refreshNow(); // the sync's pass posts b.jpg
        QTRY_VERIFY2(rig.said.contains("Posted 1 photos to “Party”."), qPrintable(rig.said.join('|')));
        QCOMPARE(rig.said.count(refused), 1);
    }

    // Photos whose post failed before it was sent wait for the next pass: the user is told that they
    // will be posted, not that they were.
    void uploadPostsLeftWaitingAreSaidToComeLater() {
        AlbumRig rig;
        QVERIFY(rig.start("post_waits"));
        chitra::Backend &backend = *rig.backend;
        QTRY_VERIFY(backend.canPostFiles() && backend.sharedAlbums().size() == 2);
        const QString files = rig.dir.filePath("files");
        QVERIFY(QDir().mkpath(files));
        for (const char *name : {"a.jpg", "b.jpg"})
            QVERIFY(write(files + "/" + name, tinyJpeg()));
        backend.uploads()->addPaths({files + "/a.jpg", files + "/b.jpg"}, "PARTY");
        QTRY_VERIFY(backend.uploads()->confirmPost());
        backend.uploads()->confirm(true);
        QTRY_VERIFY2(rig.said.contains("1 photos will be posted to “Party” later."), qPrintable(rig.said.join('|')));
        QVERIFY2(!rig.said.filter("Posted").size(), qPrintable(rig.said.join('|')));
        QVERIFY(backend.errorMessage().isEmpty());
        QVERIFY(!rig.picker()->posting());

        backend.refreshNow(); // the sync's pass posts it
        QTRY_COMPARE(backend.noticeMessage(), QString("Posted 1 photos to “Party”."));
    }

    // A pass's progress that comes after the user signed out gets no answer: the iCloud menu doesn't go
    // back to posting.
    void uploadPostProgressAfterSignOutShowsNoPosting() {
        AlbumRig rig;
        QVERIFY(rig.start("post_holds"));
        chitra::Backend &backend = *rig.backend;
        QTRY_VERIFY(backend.canPostFiles() && backend.sharedAlbums().size() == 2);
        const QString file = rig.dir.filePath("a.jpg");
        QVERIFY(write(file, tinyJpeg()));
        backend.uploads()->addPaths({file}, "PARTY");
        QTRY_VERIFY(backend.uploads()->confirmPost());
        backend.uploads()->confirm(true);
        QTRY_VERIFY(rig.picker()->postingUploads());
        QVERIFY(rig.setMode("progress_at_sign_out"));
        backend.signOut();
        QVERIFY(!rig.picker()->posting());
        QTRY_VERIFY(!backend.canUpload()); // the sidecar's capabilities, after the progress
        QVERIFY(!rig.picker()->posting() && !rig.picker()->postingUploads());
    }

    // Remove from Album waits for the user's other album changes, also while dropped files are posted.
    void removalWaitsForThePickerWhileDroppedFilesArePosted() {
        RemovalRig rig;
        QVERIFY(rig.startIn("TRIP", {"P1", "P2", "P3", "P4", "SLIB"}, "post_holds"));
        const QString file = rig.dir.filePath("a.jpg");
        QVERIFY(write(file, tinyJpeg()));
        rig.backend->uploads()->addPaths({file}, "PARTY");
        QTRY_VERIFY(rig.backend->uploads()->confirmPost());
        rig.backend->uploads()->confirm(true);
        QTRY_VERIFY(rig.picker()->postingUploads());
        rig.select({"P1"});
        rig.picker()->open();
        QTRY_VERIFY(rig.picker()->asking());
        rig.removal()->start();
        QVERIFY(!rig.removal()->removing() && !rig.removal()->asking());
        QCOMPARE(rig.backend->noticeMessage(), QString("Still saving your last change. Try again in a moment."));
        rig.picker()->cancel();
        rig.answer(); // the posts end
        QTRY_VERIFY(!rig.picker()->posting());
        QTest::qWait(50);
        QVERIFY2(rig.sent().filter("remove").isEmpty(), qPrintable(rig.sent().join('\n')));
    }

    // #22: uploads go to the Personal Library (Q29), so while only the Shared Library shows they
    // don't appear. The view stays; the Undo message, or a notice when there is none, says
    // where they went.
    void uploadsWhileOnlySharedShowsSayWhereTheyGo() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2026, 11, 30), 1, 2)));
        QVERIFY(execSql(dbPath, "UPDATE assets SET zone_name = 'SharedSync-1';"
                                "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES"
                                " ('icloud', 'TRIP', 'PrimarySync', 'album', 'Trip');"));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        const QString files = dir.filePath("files");
        QVERIFY(QDir().mkpath(files + "/Folder"));
        for (const char *name : {"a.jpg", "b.jpg", "Folder/c.jpg"})
            QVERIFY(write(files + "/" + name, tinyJpeg()));

        chitra::Backend backend(opts, new FakeFilePicker);
        chitra::UploadController *uploads = backend.uploads();
        QTRY_VERIFY(backend.canUpload() && backend.canAlbums());
        QTRY_VERIFY(!backend.userAlbums().isEmpty());
        backend.setLibrary("shared");
        uploads->addPaths({files + "/a.jpg"});
        QTRY_VERIFY2(!uploads->undoText().isEmpty(), qPrintable(backend.errorMessage()));
        QVERIFY2(uploads->undoText().endsWith("to your Personal Library"), qPrintable(uploads->undoText()));
        QCOMPARE(backend.library(), QString("shared"));
        QTRY_COMPARE(backend.wholeLibraryCount(), 3); // the placeholder is in the catalog
        QCOMPARE(backend.totalCount(), 2);
        QVERIFY(uploads->undo());
        uploads->addPaths({files + "/b.jpg"}, "TRIP");
        QTRY_VERIFY2(uploads->undoText().endsWith("to “Trip” in your Personal Library"), qPrintable(uploads->undoText()));
        QVERIFY(uploads->undo());
        // A folder asks first and has no Undo window.
        uploads->addPaths({files + "/Folder"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(true);
        QTRY_VERIFY2(backend.noticeMessage().endsWith("to your Personal Library"), qPrintable(backend.noticeMessage()));
        // Where they do appear, it says what it always did.
        backend.setLibrary("both");
        uploads->addPaths({files + "/a.jpg"});
        QTRY_VERIFY2(uploads->undoText().endsWith("to iCloud"), qPrintable(uploads->undoText()));
    }

    // What review of #242 found: pastes in the same second, pasted image data keeping an old
    // EXIF date, an Undo offered after the sidecar stopped, and an old account's queue
    // surviving a library switch.
    void uploadsKeepTheirPromisesWhenThingsGoWrong() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        const QString mode = script.left(script.size() - 3) + ".mode";
        chitra::Backend backend(opts, new FakeFilePicker);
        chitra::UploadController *uploads = backend.uploads();
        QTRY_VERIFY(backend.canUpload());

        // Camera JPEG data, pasted twice within a second: two files, both dated now.
        TiffWriter w{true};
        const QByteArray jpeg = jpegWithApp1(tinyJpeg(), w.build({}, {w.ascii(0x9003, "2015:01:02 03:04:05")}));
        const auto pasteJpeg = [&] {
            auto *mime = new QMimeData;
            mime->setData("image/jpeg", jpeg);
            QGuiApplication::clipboard()->setMimeData(mime);
            uploads->paste();
        };
        const qint64 before = QDateTime::currentMSecsSinceEpoch();
        const auto sentFiles = [&] {
            QJsonArray out;
            for (const QByteArray &line : readFile(script.left(script.size() - 3) + ".commands").split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("cmd").toString() == "upload")
                    for (const QJsonValue &f : o.value("files").toArray())
                        out.append(f);
            }
            return out;
        };
        pasteJpeg();
        QTRY_COMPARE(sentFiles().size(), 1);
        QTRY_COMPARE(uploads->pendingCount(), 1); // answered: a paste before that is turned away
        pasteJpeg();
        QTRY_COMPARE(sentFiles().size(), 2);
        const QJsonArray sent = sentFiles();
        QVERIFY(sent[0]["path"].toString() != sent[1]["path"].toString());
        for (const QJsonValue &f : sent)
            QVERIFY2(qint64(f["capture_ms"].toDouble()) >= before - 1000, "pasted data keeps its EXIF date");

        // Another account's library: nothing waiting belongs to it any more.
        QVERIFY(write(mode, "clear"));
        backend.refreshNow();
        QTRY_COMPARE(uploads->pendingCount(), 0);
        QVERIFY(uploads->undoText().isEmpty());

        // The sidecar stops with a batch in its Undo window: Undo can't reach it, so it isn't offered.
        pasteJpeg();
        QTRY_VERIFY(!uploads->undoText().isEmpty());
        QVERIFY(write(mode, "exit"));
        backend.refreshNow();
        QTRY_VERIFY(uploads->undoText().isEmpty());
        QVERIFY(!uploads->undo());
    }

    // #574: a drop on an album cancels what only the drag was downloading, not the clip that the
    // viewer waits for.
    void albumDropKeepsTheViewersClipDownloading() {
        AlbumRig rig;
        QVERIFY(rig.start({}, "INSERT INTO masters (source_id, master_id, filename, item_type) VALUES"
                              " ('icloud', 'P2', 'clip.mov', 'video');"
                              "UPDATE assets SET media_kinds = 1 WHERE asset_id = 'P2';"));
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty() && rig.backend->totalCount() == 7);
        const auto fetches = [&] { return readFile(rig.dir.filePath("upload.fetches")); };
        rig.backend->openViewer(rig.index("P2"));
        QTRY_VERIFY(fetches().contains("\"video\""));
        QVERIFY(rig.backend->viewerMediaLoading());
        rig.backend->beginDragOut(-1);
        QTRY_VERIFY(QGuiApplication::overrideCursor()); // the drag waits for the clip too
        QVERIFY(rig.backend->dropDragOnAlbum("TRIP"));
        QTRY_COMPARE(rig.commands().size(), 1);
        QCOMPARE(AlbumRig::ids(rig.commands().first()), QStringList{"P2"});
        QVERIFY2(!fetches().contains("cancel_fetches"), fetches().constData());
        QVERIFY(rig.backend->viewerMediaLoading());
    }

    // #574: what a drop couldn't add counts the photos left out before it was sent, too.
    void albumDropThatFailsCountsWhatWasLeftOut() {
        AlbumRig rig;
        QVERIFY(rig.start("add_fails:refused"));
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty() && rig.backend->totalCount() == 7);
        rig.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) {});
        rig.select({"P1", "P3", "HID"});
        QVERIFY(execSql(rig.dbPath(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'HID';"));
        rig.backend->beginDragOut(rig.index("P1"));
        QVERIFY(rig.backend->dropDragOnAlbum("TRIP"));
        QTRY_COMPARE(rig.backend->errorMessage(), QString("2 photos couldn’t be added to “Trip”."));
        QCOMPARE(rig.commands().size(), 1);
        QCOMPARE(AlbumRig::ids(rig.commands().first()), (QStringList{"P1", "P3"}));
    }

    // #686: a drop that left photos out, and whose other photos wait, never says "Added" when none was.
    void albumDropThatLeftPhotosOutSaysWhatWaits_data() {
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<QString>("message");
        QTest::newRow("some added") << QByteArray("add_waits:1") << QString("Added to “Trip”; 1 photos were left out.");
        QTest::newRow("none added") << QByteArray("add_waits:2")
                                    << QString("2 photos will be added to “Trip” later; the others were left out.");
    }

    void albumDropThatLeftPhotosOutSaysWhatWaits() {
        QFETCH(QByteArray, mode);
        QFETCH(QString, message);
        AlbumRig rig;
        QVERIFY(rig.start(mode));
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty() && rig.backend->totalCount() == 7);
        rig.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) {});
        rig.select({"P1", "P3", "HID"});
        QVERIFY(execSql(rig.dbPath(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'HID';"));
        rig.backend->beginDragOut(rig.index("P1"));
        QVERIFY(rig.backend->dropDragOnAlbum("TRIP"));
        QTRY_COMPARE(rig.backend->noticeMessage(), message);
        QCOMPARE(rig.backend->errorMessage(), QString());
        QCOMPARE(AlbumRig::ids(rig.commands().first()), (QStringList{"P1", "P3"}));
    }

    // #574: a photo shown over the open album from elsewhere (`chitra show`, Places) isn't one of
    // its photos, so the album takes it; one of its own is already in it.
    void albumDropOnTheOpenAlbumTakesAPhotoShownFromElsewhere() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty() && rig.backend->totalCount() == 7);
        rig.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) {});
        rig.backend->openAlbum("icloud", "TRIP");
        QTRY_COMPARE(rig.shown(), QStringList{"P4"});
        rig.backend->openViewer(0);
        rig.backend->beginDragOut(-1);
        QCOMPARE(rig.backend->dragAlbumProblem("TRIP"), QString("Already in “Trip”."));
        rig.backend->endDragGesture();
        rig.backend->closeViewer();

        rig.backend->openViewerForKeys({"icloud|P1"});
        QVERIFY(rig.backend->viewerOpen());
        QCOMPARE(rig.backend->viewerAsset().value("assetId").toString(), QString("P1"));
        rig.backend->beginDragOut(-1);
        QCOMPARE(rig.backend->dragAlbumProblem("TRIP"), QString());
        QVERIFY(rig.backend->dropDragOnAlbum("TRIP"));
        QTRY_COMPARE(rig.commands().size(), 1);
        QCOMPARE(rig.commands().first().value("album_id").toString(), QString("TRIP"));
        QCOMPARE(AlbumRig::ids(rig.commands().first()), QStringList{"P1"});
        QTRY_VERIFY(rig.picker()->idle());
        QVERIFY(rig.backend->errorMessage().isEmpty());
    }

    // #574: a drop while the last one's photos are still looked up says so, and sends nothing.
    void secondDropWhileTheFirstIsLookedUpSaysSo() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty() && rig.backend->totalCount() == 7);
        rig.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) {});
        rig.backend->beginDragOut(rig.index("P1"));
        QVERIFY(rig.backend->dropDragOnAlbum("TRIP"));
        rig.backend->beginDragOut(rig.index("P2"));
        QVERIFY(!rig.backend->dropDragOnAlbum("INNER"));
        QCOMPARE(rig.backend->noticeMessage(), QString("Still adding the last photos. Try again in a moment."));
        QTRY_COMPARE(rig.commands().size(), 1);
        QCOMPARE(rig.commands().first().value("album_id").toString(), QString("TRIP"));
        QCOMPARE(AlbumRig::ids(rig.commands().first()), QStringList{"P1"});
        QTRY_VERIFY(rig.picker()->idle());
        QCOMPARE(rig.commands().size(), 1);
    }

    // #574: an album needs no files, so it takes photos that couldn't be copied for other apps.
    void albumDropWorksWhenTheFilesCannotBePrepared() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_VERIFY(rig.backend->canAlbums() && !rig.backend->userAlbums().isEmpty() && rig.backend->totalCount() == 7);
        {
            chitra::CatalogDb db(rig.dbPath());
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, rig.opts.cacheDir);
            for (const auto tier : {chitra::CacheTier::Display, chitra::CacheTier::Original})
                QVERIFY(!cache.storeBytes("icloud|P1", tier, "jpg", tinyJpeg()).isEmpty());
        }
        QVERIFY(write(rig.opts.cacheDir + "/drag", "in the way of the folder for the copies"));
        rig.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) { QFAIL("nothing to hand out"); });
        const QString problem = "Couldn’t prepare the photos for dragging.";

        rig.backend->beginDragOut(rig.index("P1"));
        QTRY_VERIFY(rig.backend->dragOutFailed());
        QCOMPARE(rig.backend->errorMessage(), QString()); // waits for the release
        rig.backend->endDragGesture();
        QCOMPARE(rig.backend->errorMessage(), problem);
        rig.backend->clearNotice();

        rig.backend->beginDragOut(rig.index("P1"));
        QTRY_VERIFY(rig.backend->dragOutFailed());
        QVERIFY(rig.backend->dropDragOnAlbum("TRIP"));
        QTRY_COMPARE(rig.commands().size(), 1);
        QCOMPARE(AlbumRig::ids(rig.commands().first()), QStringList{"P1"});
        QVERIFY(rig.backend->errorMessage() != problem);
    }

    // #779: posting needs neither the user's own albums nor the files. With only Shared Albums open
    // to writes, photos whose files couldn't be prepared still drop on one and reach the Post step.
    void albumDropOnASharedAlbumNeedsOnlyPosting() {
        AlbumRig rig;
        QVERIFY(rig.start("only_shared"));
        QTRY_VERIFY(rig.backend->canSharedAlbums() && rig.backend->sharedAlbums().size() == 2
                    && rig.backend->totalCount() == 7);
        QVERIFY(!rig.backend->canAlbums());
        {
            chitra::CatalogDb db(rig.dbPath());
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, rig.opts.cacheDir);
            for (const auto tier : {chitra::CacheTier::Display, chitra::CacheTier::Original})
                QVERIFY(!cache.storeBytes("icloud|P1", tier, "jpg", tinyJpeg()).isEmpty());
        }
        QVERIFY(write(rig.opts.cacheDir + "/drag", "in the way of the folder for the copies"));
        rig.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) { QFAIL("nothing to hand out"); });
        chitra::AlbumPicker *picker = rig.picker();

        rig.backend->beginDragOut(rig.index("P1"));
        QTRY_VERIFY(rig.backend->dragOutFailed());
        QVERIFY(rig.backend->dragOutPreparing()); // the drag goes on inside the window
        QCOMPARE(rig.backend->dragAlbumProblem("PARTY"), QString());
        QVERIFY(rig.backend->dropDragOnAlbum("PARTY"));
        QTRY_VERIFY(picker->asking());
        QCOMPARE(picker->dropPost(), QString("PARTY"));
        QTest::qWait(100);
        QVERIFY(picker->asking()); // not turned away as if iCloud were out of reach
        picker->postTo("PARTY");
        QTRY_COMPARE(rig.commands().size(), 1);
        QCOMPARE(rig.commands().first().value("cmd").toString(), QString("shared_album_add"));
        QCOMPARE(AlbumRig::ids(rig.commands().first()), QStringList{"P1"});
    }

    // #779: photos dragged onto a Shared Album that takes the user's posts open the sheet at the step
    // that asks first; only Post sends them, Shared Library photos too. Cancel sends nothing.
    void albumDropOnASharedAlbumAsksBeforePosting() {
        AlbumRig rig;
        QVERIFY(rig.start());
        QTRY_VERIFY(rig.backend->canSharedAlbums() && rig.backend->sharedAlbums().size() == 2
                    && rig.backend->totalCount() == 7);
        rig.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) {});
        chitra::AlbumPicker *picker = rig.picker();

        rig.select({"P1", "SLIB"});
        rig.backend->beginDragOut(rig.index("P1"));
        QCOMPARE(rig.backend->dragAlbumProblem("PARTY"), QString());
        QVERIFY(rig.backend->dropDragOnAlbum("PARTY"));
        QTRY_VERIFY(picker->asking());
        QCOMPARE(picker->dropPost(), QString("PARTY"));
        QCOMPARE(picker->count(), 2);
        QTest::qWait(100);
        QVERIFY(rig.commands().isEmpty());
        picker->cancel();
        QVERIFY(picker->idle());
        QCOMPARE(picker->dropPost(), QString());
        QTest::qWait(100);
        QVERIFY(rig.commands().isEmpty());

        rig.select({"P3", "SLIB", "P1"});
        rig.backend->beginDragOut(rig.index("P3"));
        QVERIFY(rig.backend->dropDragOnAlbum("PARTY"));
        QTRY_VERIFY(picker->asking());
        QCOMPARE(picker->dropPost(), QString("PARTY"));
        picker->postTo("PARTY");
        QTRY_COMPARE(rig.backend->noticeMessage(), QString("Posted 3 photos to “Party”."));
        QVERIFY(picker->idle());
        QCOMPARE(picker->dropPost(), QString());
        QCOMPARE(rig.commands().size(), 1);
        QCOMPARE(rig.commands().first().value("cmd").toString(), QString("shared_album_add"));
        QCOMPARE(rig.commands().first().value("album_id").toString(), QString("PARTY"));
        QCOMPARE(AlbumRig::ids(rig.commands().first()), (QStringList{"P1", "P3", "SLIB"}));
    }

    // #779: a Shared Album that takes no posts from the user, or Shared Albums out of reach, refuse
    // the drop with a reason, and nothing is sent.
    void albumDropOnASharedAlbumThatCantTakeItIsRefused_data() {
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<bool>("writes");
        QTest::addColumn<QString>("album");
        QTest::addColumn<QString>("problem");
        QTest::newRow("no posts") << QByteArray() << true << QString("SH1")
                                  << QString("This Shared Album doesn’t take photos from Chitra.");
        QTest::newRow("no shared albums") << QByteArray("no_shared") << true << QString("PARTY")
                                          << QString("Can’t add to albums right now");
        QTest::newRow("no writes") << QByteArray() << false << QString("PARTY")
                                   << QString("Can’t add to albums right now");
    }

    void albumDropOnASharedAlbumThatCantTakeItIsRefused() {
        QFETCH(QByteArray, mode);
        QFETCH(bool, writes);
        QFETCH(QString, album);
        QFETCH(QString, problem);
        AlbumRig rig;
        QVERIFY(rig.start(mode, {}, writes));
        QTRY_VERIFY(rig.backend->canAlbums() == writes && rig.backend->sharedAlbums().size() == 2
                    && rig.backend->totalCount() == 7);
        rig.backend->setDragLauncher([](const QList<QUrl> &, const QImage &) {});
        rig.backend->beginDragOut(rig.index("P1"));
        QCOMPARE(rig.backend->dragAlbumProblem(album), problem);
        QVERIFY(!rig.backend->dropDragOnAlbum(album));
        QCOMPARE(rig.backend->errorMessage(), problem);
        QTest::qWait(100);
        QVERIFY(rig.picker()->idle());
        QCOMPARE(rig.picker()->dropPost(), QString());
        QVERIFY(rig.commands().isEmpty());
    }

    // Without a sidecar (offline, or before it starts) the queue still shows from the catalog:
    // failures, paused badges and a queued video that plays from its file.
    void uploadsWaitingInTheCatalogShowWithoutASidecar() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
        }
        const QString clip = dir.filePath("clip.mov");
        QVERIFY(write(clip, "synthetic movie"));
        QVERIFY(execSql(dbPath, ("INSERT INTO sources (source_id, kind, label) VALUES ('upload', 'upload', 'Uploads');"
                                 "INSERT INTO upload_queue (upload_id, path, state, error_code, created_ms) VALUES"
                                 " (4, '" + clip + "', 'queued', '', 1), (5, '/gone.jpg', 'failed', 'file_missing', 1);"
                                 "INSERT INTO masters (source_id, master_id, filename, item_type) VALUES"
                                 " ('upload', 'u4', 'clip.mov', 'video'), ('upload', 'u5', 'gone.jpg', 'image');"
                                 "INSERT INTO assets (source_id, asset_id, master_id, capture_epoch_ms, local_day, media_kinds) VALUES"
                                 " ('upload', 'u4', 'u4', 1757678400000, 20250912, 1),"
                                 " ('upload', 'u5', 'u5', 1757592000000, 20250911, 0);").toUtf8()));
        chitra::Backend backend(opts, new FakeFilePicker);
        chitra::UploadController *uploads = backend.uploads();
        QTRY_COMPARE(uploads->pendingCount(), 1);
        QCOMPARE(uploads->failedCount(), 1);
        QCOMPARE(uploads->tileStates().value("u4").toString(), QString("paused"));
        QCOMPARE(uploads->tileStates().value("u5").toString(), QString("failed"));
        QTRY_COMPARE(backend.totalCount(), 2);
        backend.openViewer(0); // the newest: the video
        QTRY_COMPARE(backend.viewerMediaUrl(), QUrl::fromLocalFile(clip).toString());
    }

    void uploadsAreRefusedWithTheReasonWhileWritesAreOff() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = false\n"));
        QVERIFY(write(dir.filePath("a.jpg"), tinyJpeg()));

        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QVERIFY(!backend.canUpload());
        backend.uploads()->addPaths({dir.filePath("a.jpg")});
        QVERIFY2(backend.errorMessage().contains("Allow changes to iCloud"), qPrintable(backend.errorMessage()));
        backend.uploads()->addUrls({QUrl("https://example.com/cat.jpg")});
        backend.uploads()->importFiles();
        QTest::qWait(50);
        QVERIFY(!QFile::exists(dir.filePath("upload.commands")));
        QCOMPARE(backend.totalCount(), 0);
    }

    // #183, import's side: Add Photos and Add Folder without a portal name the fix and send
    // nothing; Add Photos again once a portal is there uploads the picked file.
    void importWithoutAPortalSaysWhatToInstallAndWorksOnRetry() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(sourcePath("tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(sourcePath("sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        QVERIFY(write(dir.filePath("a.jpg"), tinyJpeg()));
        const auto uploadedFiles = [&] {
            QStringList out;
            for (const QByteArray &line : readFile(script.left(script.size() - 3) + ".commands").split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("cmd").toString() == "upload")
                    for (const QJsonValue &f : o.value("files").toArray())
                        out << f.toObject().value("path").toString();
            }
            return out;
        };

        FakePortal portal(service);
        chitra::PortalFilePicker picker(QDBusConnection::sessionBus(), service);
        chitra::Backend backend(opts, &picker);
        QTRY_VERIFY(backend.canUpload());
        for (const bool folder : {false, true}) {
            backend.clearNotice();
            folder ? backend.uploads()->importFolder() : backend.uploads()->importFiles();
            QTRY_VERIFY2(backend.errorMessage().contains("xdg-desktop-portal"), qPrintable(backend.errorMessage()));
        }

        QVERIFY(portal.start());
        portal.uris = {QUrl::fromLocalFile(dir.filePath("a.jpg")).toString()};
        backend.uploads()->importFiles();
        QTRY_COMPARE(uploadedFiles().size(), 1);
        QCOMPARE(portal.calls.size(), 1);
        QCOMPARE(portal.options(0).value("multiple").toBool(), true);
    }

    // A placeholder is drawn from the file waiting to upload, never from (or into) the cache.
    void uploadPlaceholderThumbnailComesFromTheFile() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QImage red(40, 30, QImage::Format_RGB32);
        red.fill(Qt::red);
        QVERIFY(red.save(dir.filePath("red.png")));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
        }
        QVERIFY(execSql(dbPath, ("INSERT INTO sources (source_id, kind, label) VALUES ('upload', 'upload', 'Uploads');"
                                 "INSERT INTO upload_queue (upload_id, path, state, created_ms) VALUES (3, '"
                                 + dir.filePath("red.png") + "', 'queued', 1);"
                                 "INSERT INTO masters (source_id, master_id, filename) VALUES ('upload', 'u3', 'red.png');"
                                 "INSERT INTO assets (source_id, asset_id, master_id, local_day) VALUES ('upload', 'u3', 'u3', 20250912);").toUtf8()));
        chitra::Backend backend(opts, new FakeFilePicker);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        auto response = requestImage(provider.get(), "thumb/upload%7Cu3", QSize(64, 64));
        const QImage img = response->textureFactory() ? response->textureFactory()->image() : QImage();
        QCOMPARE(img.size(), QSize(40, 30));
        QCOMPARE(img.pixelColor(20, 15), QColor(Qt::red));
        QCOMPARE(catalogRows(dbPath, "cache_entries"), 0);
    }

    // A file waiting to upload is a placeholder asset of the 'upload' source (migration 011,
    // written by the sidecar): the grid shows it at its capture date among the library's
    // photos, and the sidebar never lists the source itself.
    void uploadPlaceholdersJoinTheGridButNotTheSources() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "older";
            a.filename = "older.jpg";
            a.localDay = 20250910;
            a.captureEpochMs = 1757505600000LL; // 2025-09-10
            QVERIFY(fixtures::seedAssets(db, "icloud", {a}));
        }
        // The rows the sidecar writes for a queued file (uploads.py, db.enqueue_uploads).
        QVERIFY(execSql(dbPath,
                        "INSERT INTO sources (source_id, kind, label) VALUES ('upload', 'upload', 'Uploads');"
                        "INSERT INTO upload_queue (upload_id, path, state, created_ms) VALUES (7, '/tmp/x.jpg', 'queued', 1);"
                        "INSERT INTO masters (source_id, master_id, filename, item_type) VALUES ('upload', 'u7', 'x.jpg', 'image');"
                        "INSERT INTO assets (source_id, asset_id, master_id, capture_epoch_ms, local_day) "
                        "VALUES ('upload', 'u7', 'u7', 1757678400000, 20250912);"));

        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.allCount(), 2);
        QTRY_COMPARE(backend.totalCount(), 2);
        QCOMPARE(backend.rowModel()->assetAt(0).value("sourceId").toString(), QString("upload"));
        QCOMPARE(backend.rowModel()->assetAt(0).value("assetId").toString(), QString("u7"));
        QCOMPARE(backend.rowModel()->assetAt(1).value("assetId").toString(), QString("older"));
        QStringList kinds;
        for (const QVariant &source : backend.sources())
            kinds << source.toMap().value("kind").toString();
        QVERIFY(!kinds.isEmpty());
        QVERIFY2(!kinds.contains("upload"), qPrintable(kinds.join(',')));
    }

    // #177 / #171 boundary: uncached iCloud viewer media, display images and originals fail cleanly
    // when the running sidecar has no usable session (needs_login / offline / session_expired),
    // while already-cached media keeps opening offline.
    void viewerUnavailableSessionFailsUncachedButOpensCached() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dataDir = dir.filePath("data");
        const QString cacheDir = dir.filePath("cache");
        QVERIFY(QDir().mkpath(dataDir));
        QVERIFY(QDir().mkpath(cacheDir));

        chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
        QVERIFY(db.open());
        QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
        chitra::CacheManager cache(&db, cacheDir);

        QByteArray pngBytes;
        {
            QImage img(64, 48, QImage::Format_RGB32);
            img.fill(QColor("#2060c8"));
            QBuffer buf(&pngBytes);
            QVERIFY(buf.open(QIODevice::WriteOnly));
            QVERIFY(img.save(&buf, "PNG"));
        }
        const QByteArray fakeMp4("ftypmp42-cached-clip");

        QVector<chitra::LightAsset> assets;
        auto makeAsset = [&](const QString &id, const QString &name, qint64 ts, quint8 flags) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = id;
            a.filename = name;
            a.captureEpochMs = ts;
            a.localDay = 20261210;
            a.width = 64;
            a.height = 48;
            a.flags = flags;
            a.thumbChecksum = "th_" + id;
            a.originalChecksum = "orig_" + id;
            return a;
        };
        assets.push_back(makeAsset("vid-cached", "CACHED.MP4", 1796800005000LL, chitra::FlagVideo));
        assets.push_back(makeAsset("vid-uncached", "UNCACHED.MP4", 1796800004000LL, chitra::FlagVideo));
        assets.push_back(makeAsset("live-uncached", "LIVE.HEIC", 1796800003000LL, chitra::FlagLivePhoto));
        assets.push_back(makeAsset("photo-cached", "CACHED.JPG", 1796800002000LL, chitra::FlagNone));
        assets.push_back(makeAsset("photo-uncached", "UNCACHED.JPG", 1796800001000LL, chitra::FlagNone));
        QVERIFY(fixtures::seedAssets(db, "icloud", assets));
        {
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw), SQLITE_OK);
            QCOMPARE(sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 'live-uncached';",
                                  nullptr, nullptr, nullptr), SQLITE_OK);
            sqlite3_close(raw);
        }
        QVERIFY(!cache.storeBytes("icloud|vid-cached", chitra::CacheTier::Video, "mp4", fakeMp4).isEmpty());
        QVERIFY(!cache.storeBytes("icloud|photo-cached", chitra::CacheTier::Display, "png", pngBytes).isEmpty());
        QVERIFY(!cache.storeBytes("orig_photo-cached", chitra::CacheTier::Original, "png", pngBytes).isEmpty());

        const QString fakeSync = dir.filePath("fake-signedout-sync.py");
        const QString stateFile = dir.filePath("auth_state.txt");
        auto writeBytes = [](const QString &path, const QByteArray &data) {
            QFile f(path);
            return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
        };
        QVERIFY(writeBytes(stateFile, "needs_login"));
        QVERIFY(writeBytes(fakeSync, QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import json, pathlib, sys\n"
            "state_file = pathlib.Path(%1)\n"
            "def emit(o): sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
            "for raw in sys.stdin:\n"
            "    raw = raw.strip()\n"
            "    if not raw: continue\n"
            "    msg = json.loads(raw)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'protocol': 6, 'video_streaming': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        st = state_file.read_text().strip()\n"
            "        emit({'event': 'auth_state', 'state': st})\n"
            "    elif cmd == 'open_video':\n"
            "        emit({'event': 'video_stream_failed', 'request_id': msg.get('request_id'), 'source_id': 'icloud', 'asset_id': msg.get('asset_id')})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n").arg(QString::fromUtf8(QJsonDocument(QJsonArray{stateFile}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)).toUtf8()));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("needs_login"));

        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        // 0: cached video opens cleanly even while signed out.
        backend.openViewer(0);
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaError().isEmpty());

        // 1: uncached video fails explicitly instead of loading forever.
        backend.stepViewer(1);
        QTRY_VERIFY(!backend.viewerMediaError().isEmpty());
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaUrl().isEmpty());

        // 2: uncached Live Photo fails explicitly when playback is requested.
        backend.stepViewer(1);
        backend.startLivePhotoPlayback();
        QTRY_VERIFY(!backend.viewerMediaError().isEmpty());
        QVERIFY(!backend.viewerMediaLoading());

        // 3: cached photo display and original stay usable while signed out.
        backend.stepViewer(1);
        const auto cachedResp = requestImage(provider.get(), QStringLiteral("display/icloud%7Cphoto-cached"), QSize(128, 128));
        QVERIFY(cachedResp && cachedResp->errorString().isEmpty() && cachedResp->textureFactory() != nullptr);
        QVERIFY(backend.viewerImageError().isEmpty());
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalReady());
        QVERIFY(!backend.viewerOriginalLoading());

        // 4: uncached photo display and original fail explicitly instead of hanging forever.
        backend.stepViewer(1);
        const auto uncachedResp = requestImage(provider.get(), QStringLiteral("display/icloud%7Cphoto-uncached"), QSize(128, 128));
        QVERIFY(uncachedResp && !uncachedResp->errorString().isEmpty());
        QTRY_VERIFY(!backend.viewerImageError().isEmpty());
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalFailed());
        QVERIFY(!backend.viewerOriginalLoading());
        backend.closeViewer();
    }

    // #161: with no sidecar, a Shared Album photo's downloads fail under its own source, as a
    // library photo's do, instead of leaving the tile, the drag or the copy waiting.
    void downloadsWithoutSidecarEndForSharedAlbumPhotos() {
        const QString photo = "This photo isn’t downloaded, and iCloud can’t be reached.", video = "This video isn’t downloaded, and iCloud can’t be reached.";
        DownloadHarness h;
        QVERIFY(h.init({}));
        chitra::Backend &backend = *h.backend;
        QVERIFY(h.openSharedAlbum());

        auto thumb = h.image("thumb", "icloud_shared|sh-photo");
        QVERIFY(finishes(thumb.get()));
        QCOMPARE(thumb->errorString(), photo);

        backend.beginDragOut(0);
        QTRY_COMPARE(backend.errorMessage(), photo);
        QVERIFY(!backend.dragOutPreparing());
        backend.endDragGesture();
        QCOMPARE(h.dragLaunches, 0);

        backend.clearNotice();
        backend.copyAssetToClipboard(0);
        QTRY_COMPARE(backend.errorMessage(), photo);
        backend.clearNotice();
        backend.copyAssetToClipboard(1);
        QTRY_COMPARE(backend.errorMessage(), video);

        backend.openViewer(0);
        auto display = h.image("display", "icloud_shared|sh-photo");
        QVERIFY(finishes(display.get()));
        QCOMPARE(display->errorString(), photo);
        QTRY_COMPARE(backend.viewerImageError(), photo);
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalFailed());
        QVERIFY(!backend.viewerOriginalLoading());
        backend.stepViewer(1);
        QTRY_COMPARE(backend.viewerMediaError(), video);
        QVERIFY(!backend.viewerMediaLoading());
        backend.closeViewer();
    }

    // #501: a copy of several photos waits for the missing ones and puts files on the clipboard, apart
    // from the cache. What can't be fetched is left out and said in one line.
    void copyOfASelectionHandsOutFiles() {
        DownloadHarness h;
        QVERIFY(h.init("authenticated"));
        chitra::Backend &backend = *h.backend;
        const auto copied = [] {
            const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
            QStringList files;
            for (const QUrl &url : mime ? mime->urls() : QList<QUrl>())
                files << url.toLocalFile();
            return files;
        };
        QGuiApplication::clipboard()->clear();
        backend.selectAll();
        QCOMPARE(backend.selectedCount(), 3);
        backend.copyAssetToClipboard();
        QTRY_COMPARE(backend.noticeMessage(), QString("Downloading 2 photos…"));
        QTRY_VERIFY(h.fetches().contains("original lib-photo") && h.fetches().contains("video lib-video"));
        // All together, once they are here: not after the first one.
        QSignalSpy thumb(&backend, &chitra::Backend::assetThumbReady);
        QVERIFY(h.sidecar("ready icloud lib-photo original"));
        QVERIFY(h.sidecar("ready icloud lib-photo thumb"));
        QTRY_VERIFY(!thumb.isEmpty()); // the original came before it
        QTest::qWait(100);
        QVERIFY(copied().isEmpty());
        QVERIFY(h.sidecar("ready icloud lib-video video"));
        QTRY_COMPARE(copied().size(), 3);
        QCOMPARE(backend.noticeMessage(), QString("Copied 3 photos"));
        QStringList names;
        for (const QString &file : copied())
            names << QFileInfo(file).completeBaseName();
        QCOMPARE(names, QStringList({"CACHED", "PHOTO", "CLIP"}));

        // The pasting app may edit what it was handed.
        const QByteArray pixel = readFile(h.dir.filePath("pixel.png"));
        for (const QString &file : copied()) {
            QCOMPARE(readFile(file), pixel);
            QVERIFY(write(file, "edited"));
        }
        QCOMPARE(readFile(h.dir.filePath("cache/original/dd/ee/lib-photo.png")), pixel);
        QCOMPARE(readFile(h.dir.filePath("cache/video/dd/ee/lib-video.png")), pixel);

        // Signed out with nothing but the cached one here: that one goes, and one line says the rest didn't.
        DownloadHarness offline;
        QVERIFY(offline.init("needs_login"));
        QGuiApplication::clipboard()->clear();
        offline.backend->selectAll();
        offline.backend->copyAssetToClipboard();
        QTRY_COMPARE(copied().size(), 1);
        QCOMPARE(QFileInfo(copied().first()).completeBaseName(), QString("CACHED"));
        QCOMPARE(offline.backend->errorMessage(), QString("Couldn’t copy 2 photos"));
    }

    // #501: Favorite and Delete of a selection change what iCloud confirmed for each photo, leave out
    // what it can't change, and take at most 500. (No catalog is loaded here, hence "1 photos".)
    void selectionFavoriteAndDeleteFollowEachPhotosAnswer() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("cache")));
        const auto seed = [&](const QString &source, int from, int to) {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            if (!db.open() || !db.upsertSource({source, source, source, "{}", 0, 0}))
                return false;
            QVector<chitra::LightAsset> assets;
            for (int i = from; i < to; ++i) {
                chitra::LightAsset a;
                a.sourceId = source;
                a.assetId = QString("p%1").arg(i);
                a.filename = a.assetId + ".HEIC";
                a.captureEpochMs = 1760000010000LL - i * 1000;
                a.localDay = 20251009;
                if (i == 1)
                    a.flags |= chitra::FlagFavorite;
                assets.push_back(a);
            }
            return fixtures::seedAssets(db, source, assets);
        };
        QVERIFY(seed("icloud", 0, 503));
        QVERIFY(seed("upload", -1, 0)); // the newest: a file still on its way to iCloud
        QVERIFY(seed("icloud_shared", 600, 602)); // two photos of a Shared Album
        const QString script = dir.filePath("favorite.py");
        QVERIFY(QFile::copy(sourcePath("tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto mode = [&](const char *value) { return write(dir.filePath("favorite.mode"), value); };
        const auto sent = [&] {
            QList<QStringList> ids;
            for (const QByteArray &line : readFile(dir.filePath("favorite.commands")).split('\n')) {
                if (!line.isEmpty())
                    ids << QJsonDocument::fromJson(line).object().value("asset_ids").toVariant().toStringList();
            }
            return ids;
        };
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_VERIFY(backend.canFavorite() && backend.canDelete());
        QTRY_COMPARE(backend.totalCount(), 504);
        chitra::PhotoRowModel *model = backend.rowModel();
        const auto index = [&](const QString &id) { return model->indexForKey("icloud|" + id); };
        const auto hearts = [&] {
            QStringList on;
            for (int i = 0; i < 8; ++i) {
                if (model->assetAt(index(QString("p%1").arg(i))).value("isFavorite").toBool())
                    on << QString("p%1").arg(i);
            }
            return on;
        };

        // More than 500: known from the count alone, so nothing is worked out or sent.
        backend.selectAll();
        for (const QVariantMap &target : {backend.favoriteTarget(), backend.deleteTarget()}) {
            QVERIFY(target.value("available").toBool() && target.value("tooMany").toBool());
            QVERIFY(!target.value("enabled").toBool());
            QCOMPARE(target.value("limit").toInt(), 500);
        }
        backend.toggleFavorite();
        QCOMPARE(backend.deletableIds(), QStringList());
        // Nor does a copy start hundreds of downloads.
        backend.copyAssetToClipboard();
        QTRY_COMPARE(backend.noticeMessage(), QString("Too many photos to copy at once. Export them instead."));
        backend.clearSelection();

        // Mixed: the ones that aren't favorites are sent, and shown at once.
        for (int i = 0; i < 4; ++i)
            backend.toggleSelected(index(QString("p%1").arg(i)));
        QVERIFY(!backend.favoriteTarget().value("isFavorite").toBool());
        QCOMPARE(backend.favoriteTarget().value("count").toInt(), 4);
        QVERIFY(mode("partial:p2"));
        backend.toggleFavorite();
        QCOMPARE(hearts(), QStringList({"p0", "p1", "p2", "p3"}));
        QVERIFY(backend.favoriteTarget().value("isFavorite").toBool());
        QTRY_VERIFY(!sent().isEmpty() && sent().first() == QStringList({"p0", "p2", "p3"}));
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t favorite 1 photos"));
        QCOMPARE(hearts(), QStringList({"p0", "p1", "p3"}));
        QTRY_VERIFY(backend.favoriteTarget().value("enabled").toBool());
        QCOMPARE(hearts(), QStringList({"p0", "p1", "p3"})); // from the catalog now
        QVERIFY(!backend.favoriteTarget().value("isFavorite").toBool());

        // All of them are: off again, for all.
        backend.toggleSelected(index("p2"));
        QVERIFY(backend.favoriteTarget().value("isFavorite").toBool());
        QVERIFY(mode("success"));
        backend.toggleFavorite();
        QCOMPARE(hearts(), QStringList());
        QTRY_VERIFY(backend.favoriteTarget().value("enabled").toBool());
        QCOMPARE(sent().last(), QStringList({"p0", "p1", "p3"}));
        QCOMPARE(hearts(), QStringList());
        QCOMPARE(backend.selectedCount(), 3);

        // Delete: the refused photo stays, selected; the focus goes to the next photo left.
        QVERIFY(mode("partial:p3"));
        backend.setFocusedIndex(index("p1"));
        backend.deleteAssets(backend.deletableIds());
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t delete 1 photos"));
        QTRY_COMPARE(backend.totalCount(), 502);
        QCOMPARE(index("p0"), -1);
        QCOMPARE(index("p1"), -1);
        QCOMPARE(backend.selectedCount(), 1);
        QVERIFY(backend.isSelected(index("p3")));
        QCOMPARE(model->compositeKeyAt(backend.focusedIndex()), QString("icloud|p2"));

        // Of a mixed selection the file still uploading is left out, in one line; with the last
        // photos gone the focus falls back to the one before them.
        QVERIFY(mode("success"));
        backend.clearSelection();
        const int upload = model->indexForKey("upload|p-1");
        backend.toggleSelected(upload);
        QVERIFY(!backend.favoriteTarget().value("enabled").toBool());
        QCOMPARE(backend.deletableIds(), QStringList());
        backend.toggleSelected(index("p501"));
        backend.toggleSelected(index("p502"));
        backend.setFocusedIndex(index("p502"));
        QCOMPARE(backend.deletableIds(), QStringList({"p501", "p502"}));
        backend.deleteAssets(backend.deletableIds());
        QTRY_COMPARE(backend.totalCount(), 500);
        QCOMPARE(backend.noticeMessage(), QString("Skipped 1 photos that can’t be changed"));
        QCOMPARE(backend.selectedCount(), 0);
        QCOMPARE(model->compositeKeyAt(backend.focusedIndex()), QString("icloud|p500"));

        // Unfavorite with one not confirmed: that one stays selected by itself, so that F again
        // tries it and doesn't put the others back.
        const auto favorite = [&](const char *id) { return model->assetAt(index(id)).value("isFavorite").toBool(); };
        const auto settled = [&] { return backend.favoriteTarget().value("enabled").toBool(); };
        for (const char *id : {"p4", "p5", "p6"})
            backend.toggleSelected(index(id));
        backend.toggleFavorite();
        QTRY_VERIFY(settled() && favorite("p4") && favorite("p5") && favorite("p6"));
        QVERIFY(mode("partial:p5"));
        backend.toggleFavorite();
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t unfavorite 1 photos"));
        QTRY_VERIFY(settled());
        QVERIFY(!favorite("p4") && favorite("p5") && !favorite("p6"));
        QCOMPARE(backend.selectedCount(), 1);
        QVERIFY(backend.isSelected(index("p5")));
        QVERIFY(mode("success"));
        backend.toggleFavorite();
        QTRY_VERIFY(settled() && sent().last() == QStringList{"p5"});
        QVERIFY(!favorite("p4") && !favorite("p5") && !favorite("p6"));

        // A delete from the viewer leaves a selection made in the grid alone.
        backend.toggleSelected(index("p4"));
        backend.openViewer(index("p6"));
        QCOMPARE(backend.deletableIds(), QStringList{"p6"});
        backend.deleteAssets(backend.deletableIds());
        QTRY_COMPARE(backend.totalCount(), 499);
        backend.closeViewer();
        QCOMPARE(backend.selectedCount(), 2);
        QVERIFY(backend.isSelected(index("p4")) && backend.isSelected(index("p5")));

        // After Select All too, a photo iCloud refused to delete stays selected.
        backend.toggleFavorite();
        QTRY_VERIFY(settled() && favorite("p4") && favorite("p5"));
        backend.setView("favorites");
        QTRY_COMPARE(backend.totalCount(), 2);
        backend.selectAll();
        QCOMPARE(backend.selectedCount(), 2);
        QVERIFY(mode("partial:p5"));
        backend.clearNotice();
        backend.deleteAssets(backend.deletableIds());
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t delete 1 photos"));
        QTRY_COMPARE(backend.totalCount(), 1);
        QCOMPARE(backend.selectedCount(), 1);
        QVERIFY(backend.isSelected(index("p5")));

        // Shared Albums take no changes: opened from Sources, a selection there is offered none.
        QVERIFY(mode("success"));
        backend.showSource("icloud_shared");
        QTRY_COMPARE(backend.totalCount(), 2);
        backend.selectAll();
        QCOMPARE(backend.selectedCount(), 2);
        QVERIFY(!backend.favoriteTarget().value("available").toBool());
        QVERIFY(!backend.deleteTarget().value("available").toBool());
        QCOMPARE(backend.deletableIds(), QStringList());
    }

    // #161: signed out, the sidecar holds downloads until the next sign-in. A drag, a copy or
    // the viewer says why at once instead of waiting that long; cached media still opens, and
    // thumbnails wait for the sign-in and arrive with it.
    void downloadsWithoutSessionSayWhyAndRecoverAfterSignIn() {
        const QString gone = "Sign in to iCloud to download this.";
        const QString menu = "iCloud needs attention. Open the iCloud menu to continue.";
        for (const auto &[state, why] : QList<QPair<QString, QString>>{{"needs_login", gone}, {"offline", "This photo isn’t downloaded, and iCloud can’t be reached."},
                                                                       {"account_mismatch", menu}, {"adp_blocked", menu}}) {
            DownloadHarness h;
            QVERIFY2(h.init(state), qPrintable(state));
            h.backend->copyAssetToClipboard(1);
            QTRY_COMPARE(h.backend->errorMessage(), why);
            h.backend->clearNotice();
            h.backend->beginDragOut(2);
            QTRY_VERIFY2(!h.backend->errorMessage().isEmpty(), qPrintable(state));
            QVERIFY(!h.backend->dragOutPreparing());
        }

        DownloadHarness h;
        QVERIFY(h.init("session_expired"));
        chitra::Backend &backend = *h.backend;
        const auto blue = [](QQuickImageResponse *response) {
            std::unique_ptr<QQuickTextureFactory> texture(response->textureFactory());
            return texture && texture->image().pixelColor(4, 4) == QColor(Qt::blue);
        };

        // Cached: copies, and opens with its original.
        QGuiApplication::clipboard()->clear();
        backend.copyAssetToClipboard(0);
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied photo to clipboard"));
        backend.openViewer(0);
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalReady());

        // Not cached: the still, the original and the video say so.
        backend.stepViewer(1);
        auto display = h.image("display", "icloud|lib-photo");
        QVERIFY(finishes(display.get()));
        QCOMPARE(display->errorString(), gone);
        QTRY_COMPARE(backend.viewerImageError(), gone);
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalFailed());
        QVERIFY(!backend.viewerOriginalLoading());
        backend.stepViewer(1);
        QTRY_COMPARE(backend.viewerMediaError(), gone);
        QVERIFY(!backend.viewerMediaLoading());
        backend.closeViewer();

        // So do a copy and a drag, from the library and from a Shared Album.
        for (const bool shared : {false, true}) {
            if (shared)
                QVERIFY(h.openSharedAlbum());
            for (const int index : {shared ? 0 : 1, shared ? 1 : 2}) {
                backend.clearNotice();
                backend.copyAssetToClipboard(index);
                QTRY_COMPARE(backend.errorMessage(), gone);
                backend.clearNotice();
                backend.beginDragOut(index);
                QTRY_COMPARE(backend.errorMessage(), gone);
                QVERIFY(!backend.dragOutPreparing());
                backend.endDragGesture();
            }
        }
        QCOMPARE(h.dragLaunches, 0);

        // A thumbnail waits for the session instead; nothing anyone waits on was left queued.
        auto thumb = h.image("thumb", "icloud_shared|sh-photo");
        QSignalSpy thumbDone(thumb.get(), &QQuickImageResponse::finished);
        QTRY_VERIFY(h.fetches().contains("thumb sh-photo"));
        QCOMPARE(h.fetches().filter(QRegularExpression("^(display|original|video) ")), QStringList());
        QVERIFY(thumbDone.isEmpty());

        // Signed in again: the thumbnail arrives, and a copy, a drag and a video go through.
        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        QVERIFY(h.sidecar("ready icloud_shared sh-photo thumb"));
        QVERIFY(finishes(thumb.get()));
        QVERIFY(thumb->errorString().isEmpty());
        QVERIFY(blue(thumb.get()));

        backend.clearNotice();
        backend.copyAssetToClipboard(0);
        QTRY_VERIFY(h.fetches().contains("display sh-photo"));
        QVERIFY(h.sidecar("ready icloud_shared sh-photo display"));
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied photo to clipboard"));
        QCOMPARE(QGuiApplication::clipboard()->image().pixelColor(4, 4), QColor(Qt::blue));
        QCOMPARE(readFile(copiedFile()), readFile(h.dir.filePath("pixel.png"))); // no wait for the original

        backend.beginDragOut(0);
        QTRY_VERIFY(h.fetches().contains("original sh-photo"));
        QVERIFY(h.sidecar("ready icloud_shared sh-photo original"));
        QTRY_COMPARE(h.dragLaunches, 1);
        backend.endDragGesture();

        backend.openViewer(1);
        QTRY_VERIFY(backend.viewerMediaLoading());
        QTRY_VERIFY(h.fetches().contains("video sh-video")); // the stream failed; the download goes on
        QVERIFY(h.sidecar("ready icloud_shared sh-video video"));
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QVERIFY(backend.viewerMediaError().isEmpty());
        backend.closeViewer();
    }

    // #161: what was asked for while the session was resuming waits for it. When it turns out
    // to be gone, the copy, the drag and the viewer's video end with a message; navigating and
    // letting go stay safe, and the thumbnail still arrives with the next sign-in.
    void downloadsWaitingForResumeEndWhenTheSessionIsGone() {
        const QString gone = "Sign in to iCloud to download this.";
        DownloadHarness h;
        QVERIFY(h.init("resuming"));
        chitra::Backend &backend = *h.backend;

        auto thumb = h.image("thumb", "icloud|lib-photo");
        QSignalSpy thumbDone(thumb.get(), &QQuickImageResponse::finished);
        backend.copyAssetToClipboard(1);
        QTRY_COMPARE(backend.noticeMessage(), QString("Downloading photo for clipboard…"));
        backend.openViewer(2);
        QTRY_VERIFY(backend.viewerMediaLoading());
        backend.beginDragOut(1);
        QTRY_VERIFY(h.fetches().contains("video lib-video"));
        QTRY_VERIFY(h.fetches().contains("display lib-photo"));
        QTRY_VERIFY(h.fetches().contains("original lib-photo"));
        QTRY_VERIFY(h.fetches().contains("thumb lib-photo"));
        QVERIFY(backend.dragOutPreparing());
        QVERIFY(backend.viewerMediaLoading());

        QVERIFY(h.sidecar("auth session_expired"));
        QVERIFY(h.waitForAuth("session_expired"));
        QCOMPARE(backend.errorMessage(), gone);
        QVERIFY(!backend.dragOutPreparing());
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(!backend.viewerMediaError().isEmpty());
        backend.stepViewer(-1);
        backend.stepViewer(1);
        QVERIFY(!backend.viewerMediaLoading());
        backend.closeViewer();
        backend.endDragGesture();
        QVERIFY(thumbDone.isEmpty());

        // The copy given up on stays given up: its download landing later changes nothing.
        QGuiApplication::clipboard()->clear();
        backend.clearNotice();
        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        QVERIFY(h.sidecar("ready icloud lib-photo display"));
        QVERIFY(h.sidecar("ready icloud lib-photo original"));
        QVERIFY(h.sidecar("ready icloud lib-photo thumb"));
        QVERIFY(finishes(thumb.get()));
        QVERIFY(thumb->errorString().isEmpty());
        QCOMPARE(h.dragLaunches, 0);
        QVERIFY(QGuiApplication::clipboard()->image().isNull());
        QCOMPARE(backend.noticeMessage(), QString());

        // #318: a download refused under a session a newer sign-in is replacing is queued again,
        // with no event, until that sign-in reports. One that fails still ends the copy...
        QVERIFY(write(h.dir.filePath("auth"), "resuming"));
        backend.copyAssetToClipboard(2); // lib-video
        QTRY_VERIFY(h.fetches().contains("video lib-video"));
        backend.retryAuth();
        QCOMPARE(backend.authState(), QString("resuming"));
        QCOMPARE(backend.errorMessage(), QString()); // still waiting, for the sign-in under way
        QVERIFY(h.sidecar("auth needs_login"));
        QVERIFY(h.waitForAuth("needs_login"));
        QCOMPARE(backend.errorMessage(), QString("Sign in to iCloud to download this."));

        // ...and one that opens a session delivers it.
        backend.copyAssetToClipboard(1);
        QTRY_COMPARE(backend.errorMessage(), gone); // signed out: ends at once, as before
        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        backend.clearNotice();
        const int sent = h.fetches().count("video lib-video");
        backend.copyAssetToClipboard(2);
        QTRY_COMPARE(h.fetches().count("video lib-video"), sent + 1);
        backend.retryAuth();
        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        QVERIFY(h.sidecar("ready icloud lib-video video"));
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied video to clipboard"));
    }

    // #178: the sample library is the curated CC0 pack, opened offline and read-only.
    void demoSampleLibraryOpensReadOnly() {
        const QString sample = chitra::demo::findSampleLibrary(QCoreApplication::applicationDirPath());
        QVERIFY2(!sample.isEmpty(), "build/demo is missing: build the chitra_demo target");
        QFile manifestFile(QDir(sample).filePath("manifest.json"));
        QVERIFY(manifestFile.open(QIODevice::ReadOnly));
        const QJsonArray entries = QJsonDocument::fromJson(manifestFile.readAll()).object().value("assets").toArray();
        QVERIFY(entries.size() >= 40);

        QTemporaryDir dir;
        QString error;
        QVERIFY2(chitra::demo::installSampleLibrary(sample, dir.filePath("data"), dir.filePath("cache"), &error),
                 qPrintable(error));

        // Every photo is its CC0 original, pixel for pixel, with synthetic EXIF added for the
        // info panel; Live Photos and the video bring their clips.
        int clips = 0;
        for (const QJsonValue &value : entries) {
            const QJsonObject entry = value.toObject();
            const QString file = entry.value("file").toString();
            const QString copied = dir.filePath("cache/demo/" + file);
            const QImage demoImage(copied);
            const QImage original(sourcePath("fixtures/cc0/") + file);
            QVERIFY2(!demoImage.isNull() && demoImage == original, qPrintable(file));
            QVERIFY2(chitra::ExifReader::readFile(copied).hasCamera(), qPrintable(file));
            if (entry.contains("video_file")) {
                QVERIFY(QFileInfo(dir.filePath("cache/demo/" + entry.value("video_file").toString())).size() > 0);
                ++clips;
            }
        }
        QCOMPARE(clips, 3);

        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath("data");
        opts.cacheDir = dir.filePath("cache");
        opts.autoStartICloud = false;
        opts.demo = true;
        opts.sampleLibrary = sample;
        chitra::Backend backend(opts);
        QCOMPARE(backend.totalCount(), entries.size());
        QVERIFY(backend.favoritesCount() > 0);
        QCOMPARE(backend.geoCount(), entries.size());
        QTRY_COMPARE(backend.userAlbums().size(), 9); // Trips and eight albums
        QCOMPARE(backend.authState(), QString("offline"));
        QVERIFY(backend.demoMode());
        // Writes stay off: no sidecar ever reports a capability.
        QVERIFY(!backend.canFavorite() && !backend.canHide() && !backend.canDelete()
                && !backend.canUpload() && !backend.canAlbums());

        // The only way out is normal Chitra at its sign-in dialog, never the demo again.
        QSignalSpy relaunch(&backend, &chitra::Backend::relaunchRequested);
        backend.exploreSampleLibrary();
        QCOMPARE(relaunch.count(), 0);
        backend.leaveSampleLibrary();
        QCOMPARE(relaunch.count(), 1);
        QCOMPARE(relaunch.takeFirst().at(0).toStringList(), QStringList{"--sign-in"});
    }

    void demoOfferedOnlyOutsideTheDemo() {
        QTemporaryDir dir;
        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath("data");
        opts.cacheDir = dir.filePath("cache");
        opts.autoStartICloud = false;
        chitra::Backend missing(opts);
        QSignalSpy none(&missing, &chitra::Backend::relaunchRequested);
        missing.exploreSampleLibrary();
        missing.leaveSampleLibrary();
        QCOMPARE(none.count(), 0);
        QVERIFY(!missing.sampleLibraryAvailable());
        QVERIFY(missing.errorMessage().isEmpty());

        opts.dataDir = dir.filePath("data2");
        opts.sampleLibrary = chitra::demo::findSampleLibrary(QCoreApplication::applicationDirPath());
        chitra::Backend normal(opts);
        QVERIFY(normal.sampleLibraryAvailable());
        QSignalSpy relaunch(&normal, &chitra::Backend::relaunchRequested);
        normal.exploreSampleLibrary();
        QCOMPARE(relaunch.count(), 1);
        QCOMPARE(relaunch.takeFirst().at(0).toStringList(), QStringList{"--demo"});
    }

    // The demo's caches (Qt's own included) live in its temporary folder, which goes when it
    // quits; the environment normal Chitra is relaunched with is the one from before.
    void demoSessionRedirectsCacheAndCleansUp() {
        const QString sample = chitra::demo::findSampleLibrary(QCoreApplication::applicationDirPath());
        QVERIFY(!sample.isEmpty());
        const bool hadCacheHome = qEnvironmentVariableIsSet("XDG_CACHE_HOME");
        const QByteArray savedCacheHome = qgetenv("XDG_CACHE_HOME");
        const auto restore = qScopeGuard([&] {
            if (hadCacheHome)
                qputenv("XDG_CACHE_HOME", savedCacheHome);
            else
                qunsetenv("XDG_CACHE_HOME");
        });
        QTemporaryDir outer;
        const QString realCache = outer.filePath("real-cache");
        for (const bool set : {true, false}) {
            if (set)
                qputenv("XDG_CACHE_HOME", realCache.toUtf8());
            else
                qunsetenv("XDG_CACHE_HOME");
            QString root;
            {
                chitra::demo::Session session;
                QString error;
                QVERIFY2(session.start(sample, &error), qPrintable(error));
                root = session.root();
                QVERIFY(QFileInfo::exists(QDir(session.dataDir()).filePath("catalog.db")));
                QVERIFY(session.dataDir().startsWith(root + '/') && session.cacheDir().startsWith(root + '/'));
                QCOMPARE(QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation),
                         QDir(root).filePath("cache"));
                QCOMPARE(session.normalEnvironment().contains("XDG_CACHE_HOME"), set);
                if (set)
                    QCOMPARE(session.normalEnvironment().value("XDG_CACHE_HOME"), realCache);
            }
            QVERIFY(!root.isEmpty() && !QFileInfo::exists(root));
            QCOMPARE(qEnvironmentVariableIsSet("XDG_CACHE_HOME"), set);
            if (set)
                QCOMPARE(qEnvironmentVariable("XDG_CACHE_HOME"), realCache);
        }
        QVERIFY(!QFileInfo::exists(realCache));
    }

    // Empty or catalog-only chitra/demo directories earlier in XDG data search order must not
    // hide a complete sample library (catalog.db + media/) later in XDG_DATA_DIRS.
    void demoFindSampleLibrarySkipsIncompleteDataDir() {
        const bool hadDataHome = qEnvironmentVariableIsSet("XDG_DATA_HOME");
        const QByteArray savedDataHome = qgetenv("XDG_DATA_HOME");
        const bool hadDataDirs = qEnvironmentVariableIsSet("XDG_DATA_DIRS");
        const QByteArray savedDataDirs = qgetenv("XDG_DATA_DIRS");
        const auto restore = qScopeGuard([&] {
            if (hadDataHome)
                qputenv("XDG_DATA_HOME", savedDataHome);
            else
                qunsetenv("XDG_DATA_HOME");
            if (hadDataDirs)
                qputenv("XDG_DATA_DIRS", savedDataDirs);
            else
                qunsetenv("XDG_DATA_DIRS");
        });

        QTemporaryDir root;
        const QString appDir = root.filePath("isolated/bin");
        const QString emptyDir = root.filePath("home-data/chitra/demo");
        const QString catalogOnly = root.filePath("partial-data/chitra/demo");
        const QString valid = root.filePath("sys-data/chitra/demo");
        QVERIFY(QDir().mkpath(appDir));
        QVERIFY(QDir().mkpath(emptyDir));
        QVERIFY(QDir().mkpath(catalogOnly));
        QVERIFY(QDir().mkpath(QDir(valid).filePath("media")));

        auto touch = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::WriteOnly);
        };
        QVERIFY(touch(QDir(catalogOnly).filePath("catalog.db")));
        QVERIFY(touch(QDir(valid).filePath("catalog.db")));
        QVERIFY(touch(QDir(valid).filePath("media/photo.jpg")));

        qputenv("XDG_DATA_HOME", root.filePath("home-data").toUtf8());
        qputenv("XDG_DATA_DIRS",
                (root.filePath("partial-data") + ':' + root.filePath("sys-data")).toUtf8());
        QCOMPARE(chitra::demo::findSampleLibrary(appDir), QDir(valid).canonicalPath());
    }

    // If copying the sample catalog or media fails after XDG_CACHE_HOME is redirected,
    // Session::start() must restore XDG_CACHE_HOME, remove its temporary folder and leave
    // the real cache directory untouched.
    void demoSessionCleansUpAfterCopyFailure() {
        const bool hadCacheHome = qEnvironmentVariableIsSet("XDG_CACHE_HOME");
        const QByteArray savedCacheHome = qgetenv("XDG_CACHE_HOME");
        const bool hadTmpDir = qEnvironmentVariableIsSet("TMPDIR");
        const QByteArray savedTmpDir = qgetenv("TMPDIR");
        const auto restore = qScopeGuard([&] {
            if (hadCacheHome)
                qputenv("XDG_CACHE_HOME", savedCacheHome);
            else
                qunsetenv("XDG_CACHE_HOME");
            if (hadTmpDir)
                qputenv("TMPDIR", savedTmpDir);
            else
                qunsetenv("TMPDIR");
        });

        QTemporaryDir outer;
        const QString tmpRoot = outer.filePath("tmp");
        const QString realCache = outer.filePath("real-cache");
        const QString noCatalog = outer.filePath("broken-no-catalog");
        const QString noMedia = outer.filePath("broken-no-media");
        QVERIFY(QDir().mkpath(tmpRoot));
        QVERIFY(QDir().mkpath(noCatalog));
        QVERIFY(QDir().mkpath(noMedia));
        QFile f(QDir(noMedia).filePath("catalog.db"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();

        qputenv("TMPDIR", tmpRoot.toUtf8());
        for (const QString &brokenSample : {noCatalog, noMedia}) {
            for (const bool set : {true, false}) {
                if (set)
                    qputenv("XDG_CACHE_HOME", realCache.toUtf8());
                else
                    qunsetenv("XDG_CACHE_HOME");
                chitra::demo::Session session;
                QString error;
                QVERIFY(!session.start(brokenSample, &error));
                QVERIFY(!error.isEmpty());
                QVERIFY(session.root().isEmpty());
                QVERIFY(QDir(tmpRoot).entryList(QDir::NoDotAndDotDot | QDir::AllEntries).isEmpty());
                QCOMPARE(qEnvironmentVariableIsSet("XDG_CACHE_HOME"), set);
                if (set)
                    QCOMPARE(qEnvironmentVariable("XDG_CACHE_HOME"), realCache);
                QVERIFY(!QFileInfo::exists(realCache));
            }
        }
    }

    void focusRefreshMarksSyncStartAsFocusWhileManualRefreshDoesNot() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString fakeSync = dir.filePath("fake-sync");
        const QString logPath = fakeSync + ".commands";
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "auth = {'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''}\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    with open(sys.argv[0] + '.commands', 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    if msg['cmd'] == 'hello':\n"
            "        print(json.dumps({'event': 'hello', 'id': msg.get('id'), 'ok': True}), flush=True)\n"
            "    elif msg['cmd'] == 'auth_resume':\n"
            "        print(json.dumps(auth), flush=True)\n"
            "    elif msg['cmd'] == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto syncStarts = [&logPath]() {
            QVector<QJsonObject> out;
            for (const QByteArray &line : readFile(logPath).split('\n')) {
                const QJsonObject obj = QJsonDocument::fromJson(line).object();
                if (obj.value("cmd").toString() == "sync_start")
                    out << obj;
            }
            return out;
        };

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        // Initial authenticated sync is not focus-triggered.
        QTRY_COMPARE(syncStarts().size(), 1);
        QVERIFY(!syncStarts().at(0).contains("trigger"));

        // Window activation sends trigger="focus".
        backend.onWindowActivated();
        QTRY_COMPARE(syncStarts().size(), 2);
        QCOMPARE(syncStarts().at(1).value("trigger").toString(), QString("focus"));

        // Manual refresh (R) omits trigger="focus", including from the Shared Albums source.
        backend.refreshNow();
        QTRY_COMPARE(syncStarts().size(), 3);
        QVERIFY(!syncStarts().at(2).contains("trigger"));

        backend.showSource("icloud_shared");
        backend.refreshNow();
        QTRY_COMPARE(syncStarts().size(), 4);
        QVERIFY(!syncStarts().at(3).contains("trigger"));
    }
};

CHITRA_TEST_CLASS(SyncTests)

#include "chitra_tests_sync.moc"
