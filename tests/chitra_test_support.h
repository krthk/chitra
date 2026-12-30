#pragma once
// Core tests: what every chitra_tests_<domain>.cpp shares.
#include <QMimeData>
#include <QMutex>
#include <QClipboard>
#include <QAbstractItemModelTester>
#include <QColorSpace>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusUnixFileDescriptor>
#include <QDBusVirtualObject>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QIcon>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJSEngine>
#include <QJSValue>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickAsyncImageProvider>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QBuffer>
#include <QImageReader>
#include <QImageWriter>
#include <QSet>
#include <QRegularExpression>
#include <cmath>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QTimeZone>
#include <QTimer>
#include <QtTest>
#include <sqlite3.h>

#include <malloc.h>
#include <sqlite3.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <atomic>
#include <cstdio>
#include <unistd.h>

#include <csignal>
#include <cstring>
#include <thread>

#include "albumpicker.h"
#include "albumremoval.h"
#include "backend.h"
#include "exifreader.h"
#include "catalogloader.h"
#include "heropicker.h"
#include "cachelimit.h"
#include "config.h"
#include "cachemanager.h"
#include "catalogdb.h"
#include "dragout.h"
#include "exportcontroller.h"
#include "gridlayout.h"
#include "settingsstore.h"
#include "handout.h"
#include "cli.h"
#include "catalogquery.h"
#include "datequery.h"
#include "demo.h"
#include "filepicker.h"
#include "portalfilepicker.h"
#include "guiwatchdog.h"
#include <QResource>
#include "basemap.h"
#include "buildinfo.h"
#include "places.h"
#include "regions.h"
#include "memorytuning.h"
#include "photorowmodel.h"
#include "regiondecoder.h"
#ifdef CHITRA_HAVE_LIBHEIF
#include <libheif/heif.h>
#endif
#include "singleinstance.h"
#include "theme.h"
#include "translator.h"

#include "fixture_assets.h"
#include "standin.h"
#include "search_worker.h"
#include "indexreader.h"
#include "thumbwatchers.h"
#include "albumsmodel.h"

#include <sqlite3.h>

#include <algorithm>
#include <limits>
#include <new>
#include <vector>
#include "test_runner.h"

namespace chitra_test {


extern "C" int chitraBadAllocThrows(); // tests/throw_trace.cpp

extern "C" __attribute__((noinline)) void chitraTestBlockingGuiOperation(unsigned long ms);

// The one file on the clipboard, as a file manager reads it.
inline QString copiedFile() {
    const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
    const QList<QByteArray> lines = (mime ? mime->data("x-special/gnome-copied-files") : QByteArray()).split('\n');
    return lines.size() == 2 && lines.first() == "copy" ? QUrl::fromEncoded(lines.last()).toLocalFile() : QString();
}

inline bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

inline bool writeTestImage(const QString &path, const QColor &color, int w = 32, int h = 24,
                    QColorSpace::NamedColorSpace cs = QColorSpace::SRgb) {
    QImage img(w, h, QImage::Format_RGBA8888);
    img.setColorSpace(QColorSpace(cs));
    img.fill(color);
    return img.save(path);
}

// Restores an environment variable when the test ends.
struct EnvGuard {
    QByteArray name, old;
    bool had;
    explicit EnvGuard(const char *n) : name(n), old(qgetenv(n)), had(qEnvironmentVariableIsSet(n)) {}
    ~EnvGuard() {
        if (had)
            qputenv(name.constData(), old);
        else
            qunsetenv(name.constData());
    }
};

inline QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

inline int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// F0.8c thumbnail cap fixture: 5 iCloud photos per year in 2026 (the newest year),
// 2025, 2024 and 2023, one per day, each with a 1000-byte cached thumbnail; plus an
// orphan thumbnail, a display image, an original, and a thumb row whose rel_path
// points at the original (which eviction must never remove). Returns thumb paths by
// asset id ("orphan", "display", "original" and "evil" too).
inline QHash<QString, QString> seedCapLibrary(const QString &dataDir, const QString &cacheDir) {
    QHash<QString, QString> paths;
    QDir().mkpath(dataDir);
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return paths;
    chitra::SourceInfo icloud;
    icloud.sourceId = "icloud";
    icloud.kind = "icloud";
    icloud.label = "iCloud Photos";
    db.upsertSource(icloud);
    chitra::CacheManager cache(&db, cacheDir);
    QVector<chitra::LightAsset> assets;
    for (int year : {2026, 2025, 2024, 2023}) {
        for (int d = 1; d <= 5; ++d) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QString("a%1-%2").arg(year).arg(d);
            a.filename = a.assetId + ".HEIC";
            a.thumbChecksum = "t-" + a.assetId;
            a.localDay = year * 10000 + 300 + d;
            a.captureEpochMs = QDateTime(QDate(year, 3, d), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            a.width = 96;
            a.height = 72;
            assets.push_back(a);
            paths.insert(a.assetId, cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "jpg", QByteArray(1000, 'x')));
        }
    }
    if (!fixtures::seedAssets(db, "icloud", assets))
        return {};
    paths.insert("orphan", cache.storeBytes("t-orphan", chitra::CacheTier::Thumb, "jpg", QByteArray(1000, 'o')));
    paths.insert("display", cache.storeBytes("icloud|a2023-1", chitra::CacheTier::Display, "jpg", QByteArray(5000, 'd')));
    paths.insert("original", cache.storeBytes("o-a2023-1", chitra::CacheTier::Original, "heic", QByteArray(5000, 'O')));
    const QString originalRel = QDir(cacheDir).relativeFilePath(paths.value("original"));
    db.recordCacheEntry("t-evil", chitra::CacheTier::Thumb, originalRel, 1000, 1);
    paths.insert("evil", paths.value("original"));
    return paths;
}

inline qint64 scalarInt(const QString &dbPath, const QByteArray &sql) {
    sqlite3 *raw = nullptr;
    qint64 value = -1;
    if (sqlite3_open_v2(dbPath.toUtf8().constData(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(raw, sql.constData(), -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
            value = sqlite3_column_int64(stmt, 0);
        sqlite3_finalize(stmt);
    }
    sqlite3_close(raw);
    return value;
}

inline int catalogRows(const QString &dbPath, const char *table) {
    return int(scalarInt(dbPath, QByteArray("SELECT COUNT(*) FROM ") + table + ";"));
}

// Requests an image and waits until the response finishes.
inline std::unique_ptr<QQuickImageResponse> requestImage(QQuickAsyncImageProvider *provider, const QString &id,
                                                  const QSize &size) {
    std::unique_ptr<QQuickImageResponse> response(provider->requestImageResponse(id, size));
    QSignalSpy finished(response.get(), &QQuickImageResponse::finished);
    if (finished.isEmpty())
        finished.wait(5000);
    return response;
}

class FakeFilePicker : public chitra::FilePicker {
    Q_OBJECT
public:
    explicit FakeFilePicker(QObject *parent = nullptr) : chitra::FilePicker(parent) {}
    QString nextDirectory;
    QString nextSavePath;
    int directoryRequests = 0;
    int saveRequests = 0;

    void pickDirectory(const QString &) override {
        ++directoryRequests;
        if (!nextDirectory.isEmpty())
            emit directoryPicked(nextDirectory);
        else
            emit cancelled();
    }
    QString lastSuggestedName;
    void saveFile(const QString &, const QString &suggestedName) override {
        ++saveRequests;
        lastSuggestedName = suggestedName;
        if (!nextSavePath.isEmpty())
            emit savePathPicked(nextSavePath);
        else
            emit cancelled();
    }
    QStringList nextFiles;
    void openFiles(const QString &) override {
        if (!nextFiles.isEmpty())
            emit filesPicked(nextFiles);
        else
            emit cancelled();
    }
};

// xdg-desktop-portal's FileChooser, OpenURI and Inhibit as a test answers them, on the session bus under
// a name of its own, so no real portal (and no real dialog or inhibition) is ever involved.
// Until start() there is no portal at all; without a file chooser it answers as
// xdg-desktop-portal does when no backend for the desktop provides one.
class FakePortal : public QDBusVirtualObject {
public:
    // A per-process name, apart from parallel test runs. Empty without a session bus.
    static QString serviceName() {
        if (!QDBusConnection::sessionBus().isConnected())
            return {};
        return QStringLiteral("org.chitra.Test.Portal.p%1").arg(QCoreApplication::applicationPid());
    }

    explicit FakePortal(const QString &service)
        : m_service(service),
          m_bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("fake-") + service)) {}
    ~FakePortal() override {
        m_bus.unregisterObject(QStringLiteral("/org/freedesktop/portal/desktop"));
        m_bus.unregisterService(m_service);
        QDBusConnection::disconnectFromBus(m_bus.name());
    }

    bool start() {
        return m_bus.registerService(m_service)
            && m_bus.registerVirtualObject(QStringLiteral("/org/freedesktop/portal/desktop"), this,
                                           QDBusConnection::SubPath);
    }
    // The portal crashes: gone from the bus, with every inhibition it held.
    void stop() {
        m_bus.unregisterObject(QStringLiteral("/org/freedesktop/portal/desktop"), QDBusConnection::UnregisterTree);
        m_bus.unregisterService(m_service);
    }

    bool fileChooser = true;
    uint response = 0; // 0 picked, 1 cancelled
    QStringList uris;
    QList<QDBusMessage> calls;

    // OpenURI.OpenFile (Open with…): what the app chooser was opened for, seen through the file
    // descriptor as xdg-desktop-portal does. Set the answers before the call.
    struct Opened {
        QString path;
        QByteArray bytes;
        bool writable = false;
        QVariantMap options;
    };
    bool appChooser = true;
    QString openError;     // the call itself fails with this message
    uint openResponse = 0; // 0 an app was chosen, 1 cancelled, 2 something else
    bool holdOpen = false; // the chooser stays open
    QList<Opened> opened() const { QMutexLocker lock(&m_mutex); return m_opened; }

    // Inhibit calls, answered at once unless holdInhibit (then by answerHeldInhibits), and the
    // request objects closed since. Messages arrive on the bus's thread.
    bool holdInhibit = false;
    QList<QDBusMessage> inhibits() const { QMutexLocker lock(&m_mutex); return m_inhibits; }
    QStringList closed() const { QMutexLocker lock(&m_mutex); return m_closed; }
    int heldInhibits() const { QMutexLocker lock(&m_mutex); return int(m_held.size()); }
    void answerHeldInhibits() {
        QMutexLocker lock(&m_mutex);
        for (const QDBusMessage &message : std::as_const(m_held))
            m_bus.send(message.createReply(QVariant::fromValue(QDBusObjectPath(requestPath(message)))));
        m_held.clear();
    }
    // The request object a call's handle_token names, as xdg-desktop-portal makes it.
    static QString requestPath(const QDBusMessage &message) {
        const QVariantMap options = qdbus_cast<QVariantMap>(message.arguments().value(2));
        const QString sender = message.service().mid(1).replace(QLatin1Char('.'), QLatin1Char('_'));
        return QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2")
            .arg(sender, options.value(QStringLiteral("handle_token")).toString());
    }

    QString introspect(const QString &) const override { return {}; }
    bool handleMessage(const QDBusMessage &message, const QDBusConnection &connection) override {
        if (message.interface() == QLatin1String("org.freedesktop.portal.Request")
            && message.member() == QLatin1String("Close")) {
            QMutexLocker lock(&m_mutex);
            m_closed << message.path();
            connection.send(message.createReply());
            return true;
        }
        if (message.interface() == QLatin1String("org.freedesktop.portal.Inhibit")) {
            QMutexLocker lock(&m_mutex);
            m_inhibits << message;
            if (holdInhibit)
                m_held << message;
            else
                connection.send(message.createReply(QVariant::fromValue(QDBusObjectPath(requestPath(message)))));
            return true;
        }
        if (message.interface() == QLatin1String("org.freedesktop.portal.OpenURI")) {
            if (!appChooser || !openError.isEmpty()) {
                connection.send(appChooser
                    ? message.createErrorReply(QStringLiteral("org.freedesktop.portal.Error.Failed"), openError)
                    : message.createErrorReply(QDBusError::UnknownMethod, QStringLiteral("No such interface “OpenURI”")));
                return true;
            }
            const auto fd = message.arguments().value(1).value<QDBusUnixFileDescriptor>();
            Opened o;
            o.path = QFile::symLinkTarget(QStringLiteral("/proc/self/fd/%1").arg(fd.fileDescriptor()));
            o.writable = (::fcntl(fd.fileDescriptor(), F_GETFL) & O_ACCMODE) != O_RDONLY;
            o.options = qdbus_cast<QVariantMap>(message.arguments().value(2));
            if (QFile file; file.open(fd.fileDescriptor(), QIODevice::ReadOnly))
                o.bytes = file.readAll();
            // Taken before the test can see the call and set the next answer.
            const uint answer = openResponse;
            const bool hold = holdOpen;
            {
                QMutexLocker lock(&m_mutex);
                m_opened << o;
            }
            const QString request = requestPath(message);
            connection.send(message.createReply(QVariant::fromValue(QDBusObjectPath(request))));
            if (!hold) {
                connection.send(QDBusMessage::createSignal(request, QStringLiteral("org.freedesktop.portal.Request"),
                                                           QStringLiteral("Response"))
                                << answer << QVariantMap());
            }
            return true;
        }
        if (message.interface() != QLatin1String("org.freedesktop.portal.FileChooser"))
            return false;
        if (!fileChooser) {
            connection.send(message.createErrorReply(
                QDBusError::UnknownMethod, QStringLiteral("No such interface “org.freedesktop.portal.FileChooser”")));
            return true;
        }
        calls << message;
        const QString request = requestPath(message);
        connection.send(message.createReply(QVariant::fromValue(QDBusObjectPath(request))));
        QDBusMessage answer = QDBusMessage::createSignal(request, QStringLiteral("org.freedesktop.portal.Request"),
                                                         QStringLiteral("Response"));
        answer << response << QVariantMap{{QStringLiteral("uris"), uris}};
        connection.send(answer);
        return true;
    }

    QVariantMap options(int call) const { return qdbus_cast<QVariantMap>(calls.at(call).arguments().value(2)); }

private:
    QString m_service;
    QDBusConnection m_bus;
    mutable QMutex m_mutex;
    QList<Opened> m_opened;
    QList<QDBusMessage> m_inhibits;
    QList<QDBusMessage> m_held;
    QStringList m_closed;
};

inline chitra::Backend::Options backendOptions(const QDir &dir) {
    chitra::Backend::Options opts;
    opts.dataDir = dir.filePath("data");
    opts.cacheDir = dir.filePath("cache");
    opts.sessionDir = dir.filePath("sess");
    opts.configPath = dir.filePath("config/chitra/config.toml");
    opts.handoutDir = dir.filePath("handout");
    opts.autoStartICloud = false;
    return opts;
}
inline chitra::Backend::Options backendOptions(const QTemporaryDir &dir) { return backendOptions(QDir(dir.path())); }

// Replaces the config.toml the next Backend made from opts reads, as a user would.
inline bool writeConfig(const chitra::Backend::Options &opts, const QByteArray &toml) {
    QDir().mkpath(QFileInfo(opts.configPath).absolutePath());
    QFile file(opts.configPath);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(toml) == toml.size();
}

// A signed-in library whose originals "a" to "f" download only when the test says so: the
// sidecar ignores fetch_assets and acts on lines appended to a control file. "cached" has its
// original on disk already.
struct ExportHarness {
    QTemporaryDir dir;
    QString portalService;                      // for Open with…
    std::function<bool(const QUrl &)> openUrl = [](const QUrl &) { return false; };
    FakeFilePicker picker;
    std::unique_ptr<chitra::Backend> backend;

    bool init() {
        if (!QDir(dir.path()).mkpath("data") || !QDir(dir.path()).mkpath("cache"))
            return false;
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            QVector<chitra::LightAsset> assets;
            qint64 capture = 1760000010000LL;
            for (const char *id : {"cached", "a", "b", "c", "d", "e", "f"}) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = id;
                a.filename = a.assetId + ".HEIC";
                a.captureEpochMs = capture--;
                a.localDay = 20251009;
                assets.push_back(a);
            }
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            if (!fixtures::seedAssets(db, "icloud", assets)
                || cache.storeBytes("icloud|cached", chitra::CacheTier::Original, "heic", "original-cached").isEmpty())
                return false;
        }
        const QString fakeSync = dir.filePath("fake-sync");
        if (!write(control(), "") || !write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, os, sys, threading, time\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "control = Path(__file__).with_name('control')\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "def act(cmd, arg):\n"
            "    if cmd == 'ready':\n"
            "        rel = 'originals/dd/ee/' + arg + '.heic'\n"
            "        p = cache_dir / rel\n"
            "        p.parent.mkdir(parents=True, exist_ok=True)\n"
            "        p.write_bytes(('original-' + arg).encode())\n"
            "        emit({'event': 'asset_ready', 'asset_id': arg, 'tier': 'original', 'cache_key': 'icloud|' + arg, 'rel_path': rel})\n"
            "    elif cmd == 'fail':\n"
            "        emit({'event': 'asset_failed', 'asset_id': arg, 'tier': 'original', 'reason': 'CDN said no'})\n"
            "    elif cmd == 'auth':\n"
            "        emit({'event': 'auth_state', 'state': arg, 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'crash':\n"
            "        os._exit(3)\n"
            "def follow():\n"
            "    with control.open() as f:\n"
            "        while True:\n"
            "            line = f.readline()\n"
            "            if line:\n"
            "                act(*line.split())\n"
            "            else:\n"
            "                time.sleep(0.01)\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        threading.Thread(target=follow, daemon=True).start()\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        act('auth', 'authenticated')\n"
            "    elif cmd == 'fetch_assets':\n"
            "        with Path(__file__).with_name('fetches').open('a') as f:\n"
            "            for aid in msg.get('asset_ids', []):\n"
            "                f.write(f\"{msg.get('tier')} {aid}\\n\")\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")))
            return false;
        if (!QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
            return false;
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        opts.portalService = portalService;
        opts.openUrl = openUrl;
        if (!QDir().mkpath(opts.handoutDir))
            return false;
        backend = std::make_unique<chitra::Backend>(opts, &picker);
        return backend->totalCount() == 7 && waitForAuth("authenticated");
    }

    QString control() const { return dir.filePath("control"); }

    QStringList fetches() const {
        return QString::fromUtf8(readFile(dir.filePath("fetches"))).split('\n', Qt::SkipEmptyParts);
    }

    bool waitForFetch(const QString &entry, int minCount = 1) const {
        return QTest::qWaitFor([&] { return fetches().count(entry) >= minCount; }, 5000);
    }

    bool sidecar(const QByteArray &line) {
        QFile f(control());
        return f.open(QIODevice::WriteOnly | QIODevice::Append) && f.write(line + '\n') == line.size() + 1;
    }

    bool waitForAuth(const QString &state) {
        return QTest::qWaitFor([&] { return backend->authState() == state; }, 5000);
    }

    // Exports the photos at these grid positions (0 = cached, 1 = a, ...) into a folder.
    QString exportTo(const QString &folder, std::initializer_list<int> indices) {
        const QString path = dir.filePath(folder);
        QDir().mkpath(path);
        backend->clearSelection();
        for (int i : indices)
            backend->toggleSelected(i);
        picker.nextDirectory = path;
        picker.nextSavePath = path + "/single.heic";
        backend->exportCurrentOrSelected();
        return path;
    }
};

// A library photo and video, the same in a Shared Album, and a cached library photo, with a
// fake sidecar (or none) whose session is whatever the test says. The sidecar logs every
// command and answers only when told to, like one holding downloads until a sign-in.
struct DownloadHarness {
    QTemporaryDir dir;
    FakeFilePicker picker;
    std::unique_ptr<chitra::Backend> backend;
    std::unique_ptr<chitra::ThumbImageProvider> provider;
    int dragLaunches = 0;

    DownloadHarness();
    ~DownloadHarness();

    // auth: what the sidecar answers auth_resume with ("resuming": nothing yet); empty: no sidecar.
    bool init(const QString &auth);

    QString control() const { return dir.filePath("control"); }

    bool sidecar(const QByteArray &line) {
        QFile f(control());
        return f.open(QIODevice::WriteOnly | QIODevice::Append) && f.write(line + '\n') == line.size() + 1;
    }

    bool waitForAuth(const QString &state) {
        return QTest::qWaitFor([&] { return backend->authState() == state; }, 5000);
    }

    bool openSharedAlbum() {
        backend->openAlbum("icloud_shared", "sh-album");
        return QTest::qWaitFor([&] {
            return backend->totalCount() == 2
                && backend->rowModel()->assetAt(0).value("assetId").toString() == QLatin1String("sh-photo");
        }, 5000);
    }

    // "tier asset", in the order the UI asked the sidecar for them.
    QStringList fetches() const {
        QStringList out;
        for (const QByteArray &line : readFile(dir.filePath("commands")).split('\n')) {
            const QJsonObject msg = QJsonDocument::fromJson(line).object();
            if (msg.value("cmd").toString() != QLatin1String("fetch_assets"))
                continue;
            for (const QJsonValue &id : msg.value("asset_ids").toArray())
                out << msg.value("tier").toString() + " " + id.toString();
        }
        return out;
    }

    // Starts a request the way a QML Image does and leaves it open.
    std::unique_ptr<QQuickImageResponse> image(const QString &tier, const QString &key);
};

inline bool finishes(QQuickImageResponse *response) {
    QSignalSpy finished(response, &QQuickImageResponse::finished);
    return !finished.isEmpty() || finished.wait(5000);
}

inline QStringList filesIn(const QString &folder) {
    QStringList out;
    for (const QString &name : QDir(folder).entryList(QDir::Files, QDir::Name))
        out << name + "=" + QString::fromUtf8(readFile(folder + "/" + name));
    return out;
}

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
inline QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

// A hyprctl that answers with response.json beside it and counts its calls.
inline QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\ncat '" + directory.toUtf8() + "/response.json'\necho >> '"
                       + directory.toUtf8() + "/calls'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

inline QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
inline QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count.
inline QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}


// --- F0.8 grid index helpers -------------------------------------------------------------

// One synthetic iCloud photo, written the way chitra_sync.db upserts it.
struct SyncRow {
    QString id;
    int localDay = 0;
    qint64 captureMs = 0;
    bool favorite = false;
    bool deleted = false;
};

inline int dayNumber(const QDate &d) { return d.year() * 10000 + d.month() * 100 + d.day(); }

// perDay photos on each of `days` days counting back from `newest`, newest first.
inline QVector<SyncRow> syncRows(const QString &prefix, const QDate &newest, int days, int perDay) {
    QVector<SyncRow> rows;
    for (int d = 0; d < days; ++d) {
        const QDate day = newest.addDays(-d);
        for (int k = 0; k < perDay; ++k) {
            SyncRow r;
            r.id = QStringLiteral("%1-%2-%3").arg(prefix).arg(d, 4, 10, QLatin1Char('0')).arg(k, 3, 10, QLatin1Char('0'));
            r.localDay = dayNumber(day);
            r.captureMs = QDateTime(day, QTime(20, 0), QTimeZone::UTC).toMSecsSinceEpoch() - k * 60000LL;
            rows.push_back(r);
        }
    }
    return rows;
}

// The sidecar's upsert (masters then assets, ON CONFLICT DO UPDATE) in one transaction.
inline QByteArray syncUpsertSql(const QVector<SyncRow> &rows) {
    QByteArray sql = "BEGIN;\n";
    for (const SyncRow &r : rows) {
        const QByteArray id = r.id.toUtf8();
        sql += "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum, "
               "thumb_checksum, medium_checksum, resources_json, is_deleted) VALUES ('icloud', 'm-" + id + "', '" + id
            + ".HEIC', 'image', 4032, 3024, 'o-" + id + "', 't-" + id + "', '', '{}', 0) "
               "ON CONFLICT(source_id, master_id) DO NOTHING;\n";
        sql += "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, tz_offset_sec, local_day, "
               "added_epoch_ms, is_favorite, is_hidden, is_deleted, is_live_photo, has_adjustments, edited_checksum) "
               "VALUES ('icloud', '" + id + "', 'PrimarySync', 'm-" + id + "', " + QByteArray::number(r.captureMs) + ", 0, "
            + QByteArray::number(r.localDay) + ", 1, " + QByteArray::number(int(r.favorite)) + ", 0, "
            + QByteArray::number(int(r.deleted)) + ", 0, 0, '') "
               "ON CONFLICT(source_id, asset_id) DO UPDATE SET is_favorite = excluded.is_favorite, "
               "is_deleted = excluded.is_deleted WHERE excluded.is_favorite IS NOT assets.is_favorite "
               "OR excluded.is_deleted IS NOT assets.is_deleted;\n";
    }
    return sql + "COMMIT;\n";
}

inline QString described(const chitra::SearchQuery &query) {
    QStringList parts;
    for (const chitra::SearchChip &chip : query.chips) {
        parts << (chip.kind == chitra::SearchChip::Person  ? "person(" + chip.names.join('|') + ')'
                  : chip.kind == chitra::SearchChip::Date  ? QStringLiteral("date(%1-%2)").arg(chip.firstDay).arg(chip.lastDay)
                  : chip.kind == chitra::SearchChip::Album ? "album(" + chip.names.join('|') + ')'
                  : chip.kind == chitra::SearchChip::Place ? "place(" + chip.label + ')'
                  : chip.kind == chitra::SearchChip::MediaType ? "kind(" + chip.label + ')'
                  : chip.kind == chitra::SearchChip::Camera ? "camera(" + chip.label + ')'
                                                            : "words(" + chip.label + ')');
    }
    if (!query.text.isEmpty())
        parts << "text(" + query.text + ')';
    return parts.join(' ');
}

inline chitra::SearchQuery parseSearch(const QString &typed, const QVector<chitra::SearchChip> &before, const QStringList &people,
                                       const QLocale &locale, int thisYear, const QStringList &plain = {}) {
    chitra::SearchNames names;
    for (const QString &person : people)
        names.addPerson(person);
    QVector<chitra::SearchTurn> turns;
    for (const QString &words : plain)
        turns << chitra::SearchTurn{words, 0, true, {}};
    return chitra::readSearch(typed, before, names, locale, thisYear, turns).query;
}

// Counts the database pages (SQLite page-cache hits and misses) that statements read on
// connections opened while it exists: a deterministic measure of how many b-tree pages
// a query walked, so a query that looks up every table row shows up without timing it.
class PageReadCounter {
public:
    PageReadCounter() { sqlite3_auto_extension(reinterpret_cast<void (*)()>(&attach)); }
    ~PageReadCounter() { sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(&attach)); }
    PageReadCounter(const PageReadCounter &) = delete;
    PageReadCounter &operator=(const PageReadCounter &) = delete;
    // Pages read since the last take().
    qint64 take() { return s_pages.exchange(0); }

private:
    static int attach(sqlite3 *db, const char **, const void *) {
        sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE, &trace, nullptr);
        return SQLITE_OK;
    }
    // Resets the connection's counters when a statement starts and adds them up when it ends.
    static int trace(unsigned type, void *, void *stmt, void *) {
        sqlite3 *db = sqlite3_db_handle(static_cast<sqlite3_stmt *>(stmt));
        int hit = 0, miss = 0, high = 0;
        sqlite3_db_status(db, SQLITE_DBSTATUS_CACHE_HIT, &hit, &high, 1);
        sqlite3_db_status(db, SQLITE_DBSTATUS_CACHE_MISS, &miss, &high, 1);
        if (type == SQLITE_TRACE_PROFILE)
            s_pages += hit + miss;
        return 0;
    }
    static inline std::atomic<qint64> s_pages{0};
};

// The full reads of what the app shows, and the tables of every statement prepared, on connections opened
// while it exists.
class LibraryReads {
public:
    LibraryReads() {
        for (std::atomic<int> &n : s_reads)
            n = 0;
        s_tables.clear();
        sqlite3_auto_extension(reinterpret_cast<void (*)()>(&attach));
    }
    ~LibraryReads() {
        s_failAt = 0;
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(&attach));
    }
    LibraryReads(const LibraryReads &) = delete;
    LibraryReads &operator=(const LibraryReads &) = delete;

    enum Kind { Grid, Albums, Map, Previews, Kinds };
    int count(Kind kind) const { return s_reads[kind]; }
    QSet<QString> tables() const {
        QMutexLocker locker(&s_mutex);
        return s_tables;
    }

    // Has the nth SELECT from now fail, and with Rest all after it too: as it runs, or when it is prepared
    // (where one inside another counts as well). stopFailing() tells whether it came to that.
    enum class Fail { Step, StepAndRest, Prepare, PrepareAndRest };
    void fail(Fail how, int nth) {
        s_how = how;
        s_selects = 0;
        s_failAt = nth;
    }
    bool stopFailing() { return s_selects >= s_failAt.exchange(0); }

private:
    static bool failsNow(Fail one, Fail andRest) {
        const int at = s_failAt;
        const Fail how = s_how;
        if (at == 0 || (how != one && how != andRest))
            return false;
        const int n = ++s_selects;
        return n == at || (n > at && how == andRest);
    }
    static int attach(sqlite3 *db, const char **, const void *) {
        sqlite3_trace_v2(db, SQLITE_TRACE_STMT, &trace, nullptr);
        sqlite3_set_authorizer(db, &prepared, nullptr);
        return SQLITE_OK;
    }
    static int trace(unsigned, void *, void *stmt, void *) {
        const QByteArrayView sql(sqlite3_sql(static_cast<sqlite3_stmt *>(stmt)));
        if (sql.contains("'rpreplay%'"))
            s_reads[Grid] += !sql.contains("rowid > ?2"); // not one of new photos only
        s_reads[Albums] += sql.contains("FROM albums al ");
        s_reads[Map] += sql.contains("a.zone_name, a.local_day FROM assets a");
        s_reads[Previews] += sql.contains("p.tier='preview'");
        if (sql.startsWith("SELECT") && failsNow(Fail::Step, Fail::StepAndRest))
            sqlite3_interrupt(sqlite3_db_handle(static_cast<sqlite3_stmt *>(stmt)));
        return 0;
    }
    static int prepared(void *, int action, const char *table, const char *, const char *, const char *) {
        if (action == SQLITE_READ) {
            QMutexLocker locker(&s_mutex);
            s_tables.insert(QString::fromUtf8(table));
        }
        if (action == SQLITE_SELECT && failsNow(Fail::Prepare, Fail::PrepareAndRest))
            return SQLITE_DENY;
        return SQLITE_OK;
    }
    static inline std::atomic<int> s_reads[Kinds];
    static inline std::atomic<Fail> s_how;
    static inline std::atomic<int> s_failAt{0}, s_selects{0};
    static inline QMutex s_mutex;
    static inline QSet<QString> s_tables;
};

inline bool execSql(const QString &dbPath, const QByteArray &sql) {
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbPath.toUtf8().constData(), &db) != SQLITE_OK)
        return false;
    sqlite3_busy_timeout(db, 5000);
    char *err = nullptr;
    const int rc = sqlite3_exec(db, sql.constData(), nullptr, nullptr, &err);
    if (err) {
        qWarning("sql: %s", err);
        sqlite3_free(err);
    }
    sqlite3_close(db);
    return rc == SQLITE_OK;
}

// A migrated catalog with an iCloud source and these photos.
inline bool seedICloudCatalog(const QString &dbPath, const QVector<SyncRow> &rows) {
    chitra::CatalogDb db(dbPath);
    if (!db.open())
        return false;
    chitra::SourceInfo icloud;
    icloud.sourceId = "icloud";
    icloud.kind = "icloud";
    icloud.label = "iCloud Photos";
    if (!db.upsertSource(icloud))
        return false;
    db.close();
    return execSql(dbPath, syncUpsertSql(rows));
}

// A mock chitra-sync that answers auth_resume as signed in; each sync_start runs the next
// batch-N.sql in dir (if the test wrote one) against dbPath between a 'changes' and an 'idle'
// progress event. With idleFirst it sends only an 'idle', and that before the batch, as in a
// backfill. Returns its launcher, or empty if it couldn't be written.
inline QString writeBatchSidecar(const QTemporaryDir &dir, const QString &dbPath, bool idleFirst = false) {
    const QString mock = dir.filePath("mock_sidecar.py");
    const QString launcher = dir.filePath("chitra-sync");
    const auto executable = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
    const bool ok = write(mock, QByteArray(
        "#!/usr/bin/env python3\n"
        "import json, os, sqlite3, sys, threading, time\n"
        "db_path, batch_dir = sys.argv[sys.argv.index('--db') + 1], sys.argv[sys.argv.index('--batches') + 1]\n"
        "n = 1\n"
        "def emit(o):\n"
        "    sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
        "for line in sys.stdin:\n"
        "    msg = json.loads(line or '{}')\n"
        "    cmd = msg.get('cmd')\n"
        "    if cmd == 'auth_resume' and os.path.exists(os.path.join(batch_dir, 'unreachable')):\n"
        "        emit({'event': 'auth_state', 'state': 'offline'})\n"
        "    elif cmd == 'auth_resume' and os.path.exists(os.path.join(batch_dir, 'signed-out')):\n"
        "        emit({'event': 'auth_state', 'state': 'needs_login'})\n"
        "    elif cmd in ('auth_resume', 'auth_login'):\n"
        "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com'})\n"
        "    elif cmd == 'fetch_assets' and os.path.exists(os.path.join(batch_dir, 'has-thumbs')):\n"
        "        cache = sys.argv[sys.argv.index('--cache-dir') + 1]\n"
        "        for asset in msg['asset_ids']:\n"
        "            rel = 'thumbs/' + asset\n"
        "            os.makedirs(os.path.join(cache, 'thumbs'), exist_ok=True)\n"
        "            open(os.path.join(cache, rel), 'w').close()\n"
        "            con = sqlite3.connect(db_path, timeout=30)\n"
        "            with con: con.execute(\"INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES (?, 'thumb', ?)\", ('icloud|' + asset, rel))\n"
        "            con.close()\n"
        "            emit({'event': 'asset_ready', 'asset_id': asset, 'tier': 'thumb', 'cache_key': 'icloud|' + asset, 'rel_path': rel})\n"
        "    elif cmd == 'sign_out':\n"
        "        if msg.get('remove_library'): emit({'event': 'library_cleared'})\n"
        "        emit({'event': 'auth_state', 'state': 'needs_login'})\n"
        "    elif cmd == 'sync_start':\n"
        "        idle_first = '--idle-first' in sys.argv\n"
        "        emit({'event': 'sync_progress', 'phase': 'idle' if idle_first else 'changes', 'synced': 0, 'total': 0})\n"
        "        path = os.path.join(batch_dir, 'batch-%d.sql' % n)\n"
        "        if os.path.exists(path):\n"
        "            n += 1\n"
        "            con = sqlite3.connect(db_path, isolation_level=None)\n"
        "            con.executescript(open(path).read())\n"
        "            con.close()\n"
        "            emit({'event': 'catalog_batch', 'inserted': 1, 'updated': 0, 'deleted': 0})\n"
        "        if not idle_first:\n"
        "            emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 0, 'total': 0})\n"
        "        people = os.path.join(batch_dir, 'people.sql')\n" // these come after the idle
        "        if os.path.exists(people):\n"
        "            emit({'event': 'background_progress', 'phase': 'people', 'done': 0, 'total': 0})\n"
        "            con = sqlite3.connect(db_path, isolation_level=None)\n"
        "            con.executescript(open(people).read())\n"
        "            con.close()\n"
        "            os.remove(people)\n"
        "            faces = os.path.exists(os.path.join(batch_dir, 'faces-pending'))\n" // a faces pass that goes on
        "            emit({'event': 'background_progress', 'phase': 'faces' if faces else '', 'done': 0, 'total': 0})\n"
        "            if faces and os.path.exists(os.path.join(batch_dir, 'faces-later')):\n" // ...until faces.sql comes
        "                def faces_pass():\n"
        "                    path = os.path.join(batch_dir, 'faces.sql')\n"
        "                    while not os.path.exists(path): time.sleep(0.02)\n"
        "                    con = sqlite3.connect(db_path, isolation_level=None)\n"
        "                    con.executescript(open(path).read())\n"
        "                    con.close()\n"
        "                    os.remove(path)\n"
        "                    emit({'event': 'background_progress', 'phase': '', 'done': 0, 'total': 0})\n"
        "                threading.Thread(target=faces_pass, daemon=True).start()\n"
        "    elif cmd == 'shutdown':\n"
        "        break\n"))
        && QFile::setPermissions(mock, executable)
        && write(launcher, ("#!/bin/bash\nexec python3 '" + mock + "' --db '" + dbPath + "' --batches '"
                            + dir.path() + (idleFirst ? "' --idle-first" : "'") + " \"$@\"\n").toUtf8())
        && QFile::setPermissions(launcher, executable);
    return ok ? standIn(launcher) : QString();
}


// Every row as text (header: day/count; tile row: day/start and each photo's key and flags),
// to compare an incrementally updated model with one built from scratch.
inline QStringList modelRows(const chitra::PhotoRowModel &m) {
    QStringList out;
    for (int r = 0; r < m.rowCount(); ++r) {
        const QModelIndex i = m.index(r);
        const bool header = m.data(i, chitra::PhotoRowModel::IsHeaderRole).toBool();
        QString line = QStringLiteral("%1 %2 %3 %4")
                           .arg(header ? "H" : "T")
                           .arg(m.data(i, chitra::PhotoRowModel::LocalDayRole).toInt())
                           .arg(m.data(i, chitra::PhotoRowModel::RowStartIndexRole).toInt())
                           .arg(m.data(i, chitra::PhotoRowModel::RowTileCountRole).toInt());
        if (header)
            line += ' ' + m.data(i, chitra::PhotoRowModel::HeaderLabelRole).toString();
        for (const QVariant &t : m.data(i, chitra::PhotoRowModel::RowTilesRole).toList()) {
            const auto tile = t.value<chitra::GridTile>();
            line += ' ' + tile.compositeKey + (tile.isFavorite ? "*" : "") + '@' + QString::number(tile.flatIndex);
        }
        out << line;
    }
    return out;
}

inline QStringList referenceRows(const QVector<chitra::LightAsset> &assets, int columns) {
    chitra::PhotoRowModel ref;
    ref.setColumns(columns);
    ref.setAssets(assets);
    return modelRows(ref);
}

inline chitra::LightAsset lightAsset(const QString &id, int localDay, qint64 captureMs, bool favorite = false) {
    chitra::LightAsset a;
    a.sourceId = QStringLiteral("icloud");
    a.assetId = id;
    a.localDay = localDay;
    a.captureEpochMs = captureMs;
    a.thumbChecksum = QStringLiteral("t-") + id;
    a.flags = favorite ? chitra::FlagFavorite : chitra::FlagNone;
    return a;
}

// Catalogs dataDir/catalog.db with one downloaded photo per image file (each file cached as
// its thumbnail, display image and original). The first file is the newest.
inline bool seedPhotoFiles(const QString &dataDir, const QStringList &paths) {
    QDir().mkpath(dataDir);
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return false;
    QVector<chitra::LightAsset> assets;
    QHash<QString, QString> files;
    for (int i = 0; i < paths.size(); ++i) {
        const QFileInfo file(paths.at(i));
        chitra::LightAsset a = lightAsset(file.completeBaseName(), 20261209, 1765000000000LL - i * 1000);
        a.filename = file.fileName();
        const QSize size = QImageReader(file.absoluteFilePath()).size();
        a.width = size.width();
        a.height = size.height();
        files.insert(a.assetId, file.absoluteFilePath());
        assets << a;
    }
    return fixtures::seedAssets(db, QStringLiteral("icloud"), assets, files);
}

// Lays out `assets` in grid order (local_day DESC, capture DESC, asset_id DESC).
inline void sortGridOrder(QVector<chitra::LightAsset> &assets) {
    std::sort(assets.begin(), assets.end(), [](const chitra::LightAsset &a, const chitra::LightAsset &b) {
        if (a.localDay != b.localDay)
            return a.localDay > b.localDay;
        if (a.captureEpochMs != b.captureEpochMs)
            return a.captureEpochMs > b.captureEpochMs;
        return a.assetId.toUtf8() > b.assetId.toUtf8();
    });
}

// Correctness tests only guard against algorithmic blowups (a full rebuild, O(n^2)) in
// Release builds, at 5x the 10 ms constitution budget. The budget itself is gated by the
// bench (layout_recompute_*), where load and machine are controlled. Debug and sanitizer
// builds are too slow and too variable to time: they only log.
inline constexpr double kLayoutBlowupGuardMs = 50.0;

// The keys of every row the shortcuts panel shows, in its order.
inline QStringList shortcutKeys(QQuickItem *item) {
    QStringList keys;
    if (item->objectName() == "shortcutRow" && item->isVisible())
        keys << item->property("keys").toString();
    for (QQuickItem *child : item->childItems())
        keys << shortcutKeys(child);
    return keys;
}

// Smooth gradients plus a blue block, so a wrongly oriented or shifted region shows.
inline QImage zoomPattern(int w, int h) {
    QImage img(w, h, QImage::Format_RGB32);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            img.setPixelColor(x, y, QColor(x * 255 / (w - 1), y * 255 / (h - 1), (x < w / 3 && y < h / 2) ? 220 : 40));
    return img;
}

inline double meanAbsDiff(const QImage &a, const QImage &b) {
    if (a.size() != b.size() || a.isNull())
        return 1e9;
    const QImage x = a.convertToFormat(QImage::Format_RGB32);
    const QImage y = b.convertToFormat(QImage::Format_RGB32);
    double sum = 0;
    for (int j = 0; j < x.height(); ++j)
        for (int i = 0; i < x.width(); ++i) {
            const QRgb p = x.pixel(i, j), q = y.pixel(i, j);
            sum += qAbs(qRed(p) - qRed(q)) + qAbs(qGreen(p) - qGreen(q)) + qAbs(qBlue(p) - qBlue(q));
        }
    return sum / (3.0 * x.width() * x.height());
}

#ifdef CHITRA_HAVE_LIBHEIF
// heif_context_encode_grid ignores image_orientation; add_grid_image writes the irot box.
// A size smaller than the 2x2 grid pads the right and bottom tiles, as cameras do.
inline bool writeHeifGrid(const QString &path, const QList<QColor> &colors, int tile, heif_orientation orientation,
                   QSize size = {}) {
    if (!size.isValid())
        size = QSize(tile * 2, tile * 2);
    heif_context *ctx = heif_context_alloc();
    heif_encoder *encoder = nullptr;
    heif_image_handle *grid = nullptr;
    const auto cleanup = qScopeGuard([&] {
        if (grid)
            heif_image_handle_release(grid);
        if (encoder)
            heif_encoder_release(encoder);
        heif_context_free(ctx);
    });
    if (heif_context_get_encoder_for_format(ctx, heif_compression_HEVC, &encoder).code != heif_error_Ok)
        return false;
    heif_encoder_set_lossy_quality(encoder, 95);
    heif_encoding_options *opts = heif_encoding_options_alloc();
    opts->image_orientation = orientation;
    const heif_error gridErr = heif_context_add_grid_image(
        ctx, uint32_t(size.width()), uint32_t(size.height()), 2, 2, opts, &grid);
    heif_encoding_options_free(opts);
    if (gridErr.code != heif_error_Ok || !grid)
        return false;
    for (int i = 0; i < colors.size(); ++i) {
        heif_image *img = nullptr;
        if (heif_image_create(tile, tile, heif_colorspace_RGB, heif_chroma_interleaved_RGB, &img).code != heif_error_Ok)
            return false;
        const auto freeImg = qScopeGuard([img] { heif_image_release(img); });
        heif_image_add_plane(img, heif_channel_interleaved, tile, tile, 8);
        size_t stride = 0;
        uint8_t *p = heif_image_get_plane2(img, heif_channel_interleaved, &stride);
        const QColor color = colors.at(i);
        for (int y = 0; y < tile; ++y)
            for (int x = 0; x < tile; ++x) {
                uint8_t *px = p + y * stride + x * 3;
                px[0] = uint8_t(color.red());
                px[1] = uint8_t(color.green());
                px[2] = uint8_t(color.blue());
            }
        if (heif_context_add_image_tile(ctx, grid, uint32_t(i % 2), uint32_t(i / 2), img, encoder).code != heif_error_Ok)
            return false;
    }
    return heif_context_write_to_file(ctx, QFile::encodeName(path).constData()).code == heif_error_Ok;
}
#endif

// Qt's JPEG writer bakes orientation into pixels, so the EXIF tag is inserted by hand.
inline QByteArray jpegWithExifOrientation(const QByteArray &jpeg, int orientation) {
    if (jpeg.size() < 2 || jpeg.at(0) != char(0xff) || jpeg.at(1) != char(0xd8))
        return {};
    QByteArray tiff;
    tiff.append("II", 2);
    tiff.append("\x2a\x00", 2);
    tiff.append("\x08\x00\x00\x00", 4);
    tiff.append("\x01\x00", 2);
    tiff.append("\x12\x01\x03\x00\x01\x00\x00\x00", 8);
    tiff.append(char(orientation));
    tiff.append("\x00\x00\x00", 3);
    tiff.append(4, '\0');
    QByteArray payload;
    payload.append("Exif\0\0", 6);
    payload.append(tiff);
    QByteArray app1;
    app1.append("\xff\xe1", 2);
    const quint16 len = quint16(payload.size() + 2);
    app1.append(char(len >> 8));
    app1.append(char(len & 0xff));
    app1.append(payload);
    return jpeg.left(2) + app1 + jpeg.mid(2);
}

// A TIFF block for an EXIF APP1 segment: IFD0 entries plus an Exif sub-IFD, in either byte order.
struct TiffEntry {
    quint16 tag = 0;
    quint16 type = 0;
    quint32 count = 0;
    QByteArray data; // already in the TIFF's byte order
};

struct TiffWriter {
    bool le = true;
    QByteArray u16(quint16 v) const {
        QByteArray b(2, '\0');
        b[le ? 0 : 1] = char(v & 0xff);
        b[le ? 1 : 0] = char(v >> 8);
        return b;
    }
    QByteArray u32(quint32 v) const {
        QByteArray b(4, '\0');
        for (int i = 0; i < 4; ++i)
            b[le ? i : 3 - i] = char((v >> (8 * i)) & 0xff);
        return b;
    }
    TiffEntry ascii(quint16 tag, const QByteArray &text) const {
        return {tag, 2, quint32(text.size() + 1), text + '\0'};
    }
    TiffEntry shortValue(quint16 tag, quint16 v) const { return {tag, 3, 1, u16(v)}; }
    TiffEntry rational(quint16 tag, qint32 num, qint32 den, bool sign = false) const {
        return {tag, quint16(sign ? 10 : 5), 1, u32(quint32(num)) + u32(quint32(den))};
    }
    QByteArray build(const QVector<TiffEntry> &ifd0In, const QVector<TiffEntry> &exif) const {
        QVector<TiffEntry> ifd0 = ifd0In;
        const quint32 ifd0Size = quint32(2 + 12 * (ifd0.size() + (exif.isEmpty() ? 0 : 1)) + 4);
        const quint32 exifOffset = 8 + ifd0Size;
        if (!exif.isEmpty())
            ifd0.push_back({0x8769, 4, 1, u32(exifOffset)});
        const quint32 exifSize = exif.isEmpty() ? 0 : quint32(2 + 12 * exif.size() + 4);
        quint32 dataOffset = exifOffset + exifSize;
        QByteArray data;
        auto table = [&](const QVector<TiffEntry> &entries) {
            QByteArray t = u16(quint16(entries.size()));
            for (const TiffEntry &e : entries) {
                t += u16(e.tag) + u16(e.type) + u32(e.count);
                if (e.data.size() <= 4) {
                    t += e.data + QByteArray(4 - e.data.size(), '\0');
                } else {
                    t += u32(dataOffset + quint32(data.size()));
                    data += e.data;
                }
            }
            return t + u32(0);
        };
        QByteArray out = le ? QByteArray("II\x2a\x00", 4) : QByteArray("MM\x00\x2a", 4);
        out += u32(8);
        out += table(ifd0);
        if (!exif.isEmpty())
            out += table(exif);
        return out + data;
    }
};

// What an iPhone writes into Apple's thumbnail derivative (values from a synthetic shot).
inline QByteArray iphoneExifTiff(bool littleEndian) {
    TiffWriter w{littleEndian};
    return w.build({w.ascii(0x010F, "Apple"), w.ascii(0x0110, "iPhone 16 Pro")},
                   {w.rational(0x829A, 1, 120), w.rational(0x829D, 178, 100), w.shortValue(0x8827, 80),
                    w.rational(0x9204, -1, 3, true), w.rational(0x920A, 6765, 1000), w.shortValue(0xA405, 24),
                    w.ascii(0xA434, "iPhone 16 Pro back triple camera 6.765mm f/1.78")});
}

inline QByteArray jpegWithApp1(const QByteArray &jpeg, const QByteArray &tiff) {
    QByteArray payload = QByteArray("Exif\0\0", 6) + tiff;
    QByteArray app1("\xff\xe1", 2);
    const quint16 len = quint16(payload.size() + 2);
    app1.append(char(len >> 8));
    app1.append(char(len & 0xff));
    return jpeg.left(2) + app1 + payload + jpeg.mid(2);
}

inline QByteArray tinyJpeg() {
    QImage img(16, 12, QImage::Format_RGB32);
    img.fill(Qt::darkCyan);
    QByteArray bytes;
    QBuffer buf(&bytes);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "JPEG");
    return bytes;
}

// Six iCloud photos on six days (p1 oldest), a fake sidecar that logs
// every command and never answers a fetch, and p3 already cached.
struct ViewportThumbFixture {
    QTemporaryDir dir;
    chitra::Backend::Options opts;
    FakeFilePicker picker;

    ViewportThumbFixture() {
        QDir(dir.path()).mkpath("data");
        QDir(dir.path()).mkpath("cache");
        const QString cached = dir.filePath("p3.png");
        QVERIFY(writeTestImage(cached, Qt::darkCyan, 64, 48));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (int i = 1; i <= 6; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QByteArray("p") + QByteArray::number(i);
                a.filename = a.assetId + ".HEIC";
                a.localDay = 20251001 + (i - 1);
                a.captureEpochMs = QDateTime(QDate(a.localDay / 10000, a.localDay / 100 % 100, a.localDay % 100),
                                             QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, {{"p3", cached}}));
        }
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(o):\n"
            "    sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    open(sys.argv[1], 'a').write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True}); break\n");
        // The sidecar is started with the log path inserted as argv[1] by this wrapper.
        const QString inner = dir.filePath("fake-inner.py");
        QVERIFY(write(inner, script));
        const QString wrapper = dir.filePath("fake-sync");
        QVERIFY(write(wrapper, "#!/bin/sh\nexec python3 '" + inner.toUtf8() + "' '" + logPath().toUtf8() + "'\n"));
        QVERIFY(QFile::setPermissions(wrapper, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(wrapper);
    }

    QString logPath() const { return dir.filePath("sidecar_cmds.jsonl"); }

    // The asset ids of every thumbnail fetch the sidecar was sent, in order.
    QList<QStringList> thumbRequests() const {
        QList<QStringList> out;
        for (const QByteArray &line : readFile(logPath()).split('\n')) {
            const QJsonObject o = QJsonDocument::fromJson(line).object();
            if (o.value("cmd").toString() != "fetch_assets" || o.value("tier").toString() != "thumb")
                continue;
            QStringList ids;
            for (const QJsonValue &v : o.value("asset_ids").toArray())
                ids.push_back(v.toString());
            out.push_back(ids);
        }
        return out;
    }
};

namespace cliq = chitra::query;

// A small catalog with every case `chitra search` has to tell apart (#18). Returns false
// with the SQLite message on stderr. oneSchemaBehind: as the build before the last migration
// left it, for a command to upgrade (#704).
inline bool writeCliCatalog(const QString &dataDir, bool oneSchemaBehind = false) {
    const QString dbPath = QDir(dataDir).filePath(QStringLiteral("catalog.db"));
    if (oneSchemaBehind) {
        QVector<chitra::MigrationStep> steps = chitra::SchemaMigrations::load(chitra::SchemaMigrations::defaultDirectory());
        steps.removeLast();
        sqlite3 *raw = nullptr;
        const bool made = sqlite3_open(dbPath.toUtf8().constData(), &raw) == SQLITE_OK
            && chitra::SchemaMigrations::migrate(raw, dbPath, steps).status == chitra::MigrationOutcome::Status::Migrated;
        sqlite3_close(raw);
        if (!made)
            return false;
    } else {
        chitra::CatalogDb db(dbPath);
        QString error;
        if (!db.open(&error)) {
            qWarning("%s", qPrintable(error));
            return false;
        }
    }
    QString sql = QStringLiteral(
        "INSERT INTO sources (source_id, kind, label) VALUES "
        "('icloud','icloud','iCloud'), ('icloud_shared','icloud_shared','Shared Albums'), "
        "('upload','upload','Uploads');");
    const auto add = [&sql](const QString &source, const QString &id, const QString &zone, const QString &utc,
                            int tzHours, int localDay, const QString &type, int kinds, bool favorite, bool hidden,
                            bool deleted, const QString &lat, const QString &lon, const QString &filename) {
        const qint64 ms = QDateTime::fromString(utc, Qt::ISODate).toMSecsSinceEpoch();
        sql += QStringLiteral("INSERT INTO masters (source_id, master_id, filename, item_type, width, height, "
                              "thumb_checksum, original_checksum) VALUES ('%1','m-%2','%3','%4',4032,3024,"
                              "'t-%2','o-%2');")
                   .arg(source, id, filename, type);
        sql += QStringLiteral("INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                              "tz_offset_sec, local_day, added_epoch_ms, media_kinds, is_favorite, is_hidden, "
                              "is_deleted, latitude, longitude, duration_ms) VALUES ('%1','%2','%3','m-%2',")
                   .arg(source, id, zone);
        sql += QStringLiteral("%1,%2,%3,%1,%4,%5,%6,").arg(ms).arg(tzHours * 3600).arg(localDay).arg(kinds)
                   .arg(int(favorite)).arg(int(hidden));
        sql += QStringLiteral("%1,%2,%3,%4);").arg(int(deleted)).arg(lat, lon).arg(type == QLatin1String("video") ? 12500 : 0);
    };
    const QString none = QStringLiteral("NULL");
    const QString parisLat = QStringLiteral("48.857"), parisLon = QStringLiteral("2.352");
    const QString primary = QStringLiteral("PrimarySync"), sharedZone = QStringLiteral("SharedSync-1");
    // Taken on 9 March in UTC, 10 March where it was taken.
    add("icloud", "a1", primary, "2024-03-09T20:00:00Z", 9, 20240310, "image", 0, true, false, false,
        parisLat, parisLon, QStringLiteral("IMG\x1b[31m.HEIC"));
    add("icloud", "a2", primary, "2024-05-01T12:00:00Z", 1, 20240501, "video", chitra::MediaVideo, false, false, false,
        "51.507", "-0.128", "IMG_2.MOV");
    // Versailles: 17 km from the middle of Paris, in the Shared Library.
    add("icloud", "a3", sharedZone, "2023-07-01T12:00:00Z", 2, 20230701, "image", chitra::MediaScreenshot, true,
        false, false, "48.804", "2.120", "IMG_3.PNG");
    add("icloud", "a4", primary, "2022-01-01T12:00:00Z", 0, 20220101, "image", chitra::MediaPanorama, false, false,
        false, none, none, "IMG_4.JPG");
    // Either side of the antimeridian.
    add("icloud", "east", primary, "2021-02-02T12:00:00Z", 12, 20210203, "image", 0, false, false, false,
        "-17.0", "179.95", "E.JPG");
    add("icloud", "west", primary, "2021-02-01T12:00:00Z", -12, 20210201, "image", 0, false, false, false,
        "-17.0", "-179.95", "W.JPG");
    add("icloud", "hidden", primary, "2024-03-10T12:00:00Z", 0, 20240310, "image", 0, true, true, false,
        parisLat, parisLon, "H.HEIC");
    add("icloud", "deleted", primary, "2024-03-10T13:00:00Z", 0, 20240310, "image", 0, true, false, true,
        parisLat, parisLon, "D.HEIC");
    add("icloud_shared", "s1", "", "2024-06-01T12:00:00Z", 0, 20240601, "image", 0, false, false, false,
        none, none, "S.JPG");
    add("upload", "u1", primary, "2024-07-01T12:00:00Z", 0, 20240701, "image", 0, false, false, false,
        none, none, "U.JPG");

    const auto details = [&sql](const QString &id, const QString &make, const QString &model, const QString &lens) {
        sql += QStringLiteral("INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model, lens_model) "
                              "VALUES ('icloud','%1','%2','%3','%4');")
                   .arg(id, make, model, lens);
    };
    details("a1", "Apple", "iPhone 15 Pro", "iPhone 15 Pro back camera");
    details("a2", "SONY", "ILCE-7M4", "FE 35mm F1.8");
    details("a3", "Apple", "iPhone 15 Pro", "");
    details("hidden", "Leica", "Q3", "Summilux");
    details("deleted", "Leica", "Q3", "Summilux");
    sql += QStringLiteral(
        "UPDATE asset_details SET f_number = 1.8, iso = 64, exposure_bias = 0, keywords = '[\"tower\"]', "
        "view_count = 3, burst_flags = 20 WHERE asset_id = 'a1';"
        "INSERT INTO albums (source_id, album_id, kind, title, parent_id) VALUES "
        "('icloud','f1','folder','Places',''), ('icloud','trip','album','Trip','f1'), "
        "('icloud','dup1','album','Dup',''), ('icloud','dup2','album','Dup',''), "
        "('icloud_shared','fam','shared','Family','');"
        "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES "
        "('icloud','trip','a1'), ('icloud','trip','a2'), ('icloud','trip','hidden'), ('icloud','trip','deleted'), "
        "('icloud_shared','fam','s1'), ('upload','trip','u1');"
        // One thumbnail on disk, and a row that points outside the cache.
        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES "
        "('t-a1','thumb','thumbs/a1.jpg'), ('icloud|a1','display','../outside.jpg');");

    sqlite3 *raw = nullptr;
    if (sqlite3_open(dbPath.toUtf8().constData(), &raw) != SQLITE_OK)
        return false;
    char *message = nullptr;
    const bool ok = sqlite3_exec(raw, sql.toUtf8().constData(), nullptr, nullptr, &message) == SQLITE_OK;
    if (!ok)
        qWarning("%s", message);
    sqlite3_free(message);
    sqlite3_close(raw);
    return ok;
}

inline QStringList cliIds(const QJsonObject &result) {
    QStringList ids;
    for (const QJsonValue &asset : result.value(QStringLiteral("assets")).toArray())
        ids << asset.toObject().value(QStringLiteral("id")).toString();
    return ids;
}

// "key:count:favorites" per group, in order.
inline QStringList cliGroups(const QJsonObject &result) {
    QStringList groups;
    for (const QJsonValue &value : result.value(QStringLiteral("groups")).toArray()) {
        const QJsonObject g = value.toObject();
        groups << QStringLiteral("%1:%2:%3")
                      .arg(g.value(QStringLiteral("key")).toString(QStringLiteral("?")))
                      .arg(g.value(QStringLiteral("count")).toInt())
                      .arg(g.value(QStringLiteral("favorites")).toInt());
    }
    return groups;
}

// A session bus of its own at runtimeDir/bus, which is where a process with that XDG_RUNTIME_DIR and no
// DBUS_SESSION_BUS_ADDRESS looks for one. Without any, a command won't upgrade a library (#704): it can't
// tell whether a window has it open.
struct PrivateBus {
    QProcess daemon;
    bool start(const QString &runtimeDir) {
        if (!QDir().mkpath(runtimeDir)) // first: the daemon binds its socket there
            return false;
        daemon.start("dbus-daemon", {"--config-file=" CHITRA_SOURCE_DIR "/tests/session-bus.conf", "--nofork",
                                     "--address=unix:path=" + runtimeDir + "/bus", "--print-address=1"});
        return daemon.waitForStarted() && daemon.waitForReadyRead(10000) && daemon.readLine().startsWith("unix:");
    }
    ~PrivateBus() {
        daemon.terminate();
        daemon.waitForFinished();
    }
};

// `chitra mcp` over its pipes, on the library under `home`, with no desktop session to reach.
struct McpClient {
    QProcess server;
    int lastId = 0;

    bool start(const QString &home, const QStringList &args = {}, const QString &maxReadMb = {}) {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        if (!maxReadMb.isEmpty())
            env.insert("CHITRA_MCP_MAX_READ_MB", maxReadMb);
        env.insert("HOME", home);
        env.insert("XDG_DATA_HOME", home + "/data");
        env.insert("XDG_CACHE_HOME", home + "/cache");
        env.insert("XDG_CONFIG_HOME", home + "/config");
        env.insert("XDG_RUNTIME_DIR", home + "/run");
        env.insert("CHITRA_OFFLINE", "1"); // no chitra-sync: single_instance_tests.cpp has one for `get`
        for (const char *name : {"DISPLAY", "WAYLAND_DISPLAY", "QT_QPA_PLATFORM", "DBUS_SESSION_BUS_ADDRESS"})
            env.remove(QLatin1String(name));
        server.setProcessEnvironment(env);
        server.start(QCoreApplication::applicationDirPath() + "/chitra", QStringList{"mcp"} + args);
        return server.waitForStarted();
    }
    // The next line the server wrote, which must be one JSON-RPC message.
    QJsonObject next() {
        while (!server.canReadLine()) {
            if (!server.waitForReadyRead(30000))
                return {};
        }
        const QJsonObject message = QJsonDocument::fromJson(server.readLine()).object();
        return message.value("jsonrpc") == QJsonValue("2.0") ? message : QJsonObject();
    }
    QByteArray request(const QString &method, const QJsonObject &params = {}) {
        return QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", ++lastId}, {"method", method},
                                         {"params", params}}).toJson(QJsonDocument::Compact) + '\n';
    }
    QJsonObject ask(const QString &method, const QJsonObject &params = {}) {
        server.write(request(method, params));
        const QJsonObject reply = next();
        return reply.value("id").toInt() == lastId ? reply : QJsonObject();
    }
    QJsonObject initialize(const QString &version = QStringLiteral("2025-11-25")) {
        return ask("initialize", {{"protocolVersion", version}, {"capabilities", QJsonObject()},
                                  {"clientInfo", QJsonObject{{"name", "test"}, {"version", "1"}}}})
            .value("result").toObject();
    }
    QJsonObject call(const QString &tool, const QJsonObject &arguments = {}) {
        return ask("tools/call", {{"name", tool}, {"arguments", arguments}}).value("result").toObject();
    }
    // A successful call's data, which the text block repeats.
    static QJsonObject data(const QJsonObject &result) {
        const QJsonObject structured = result.value("structuredContent").toObject();
        const QString text = result.value("content").toArray().at(0).toObject().value("text").toString();
        return !result.value("isError").toBool() && QJsonDocument::fromJson(text.toUtf8()).object() == structured
            ? structured : QJsonObject();
    }
    static QString errorText(const QJsonObject &result) {
        return result.value("isError").toBool()
            ? result.value("content").toArray().at(0).toObject().value("text").toString() : QString();
    }
    static int errorCode(const QJsonObject &reply) { return reply.value("error").toObject().value("code").toInt(); }
};

// A backend whose sidecar is upload_sidecar.py, with photos P1 and P2 to propose.
struct ProposalRig {
    QTemporaryDir dir;
    chitra::Backend::Options opts;
    QList<QJsonObject> answers; // before backend: its last answers can come as it stops
    std::unique_ptr<chitra::Backend> backend;

    bool start(const QByteArray &mode) {
        opts = backendOptions(dir);
        if (!QDir().mkpath(opts.dataDir))
            return false;
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db"), script = dir.filePath("upload.py");
        {
            chitra::CatalogDb db(dbPath);
            if (!db.open())
                return false;
        }
        qputenv("CHITRA_TEST_SYNC_SRC",
                QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        if (!execSql(dbPath, "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos');"
                             "INSERT INTO assets (source_id, asset_id, master_id, zone_name, capture_epoch_ms, local_day)"
                             " VALUES ('icloud', 'P1', 'P1', 'PrimarySync', 1757678400000, 20250912),"
                             " ('icloud', 'P2', 'P2', 'PrimarySync', 1757678300000, 20250912);")
            || !QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script)
            || !QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner)
            || !writeConfig(opts, "[icloud]\nwrites = true\n") || !setMode(mode))
            return false;
        backend = std::make_unique<chitra::Backend>(opts, new FakeFilePicker);
        return true;
    }
    bool setMode(const QByteArray &mode) { return write(dir.filePath("upload.mode"), mode); }
    void propose();
    QString last(const char *key) const { return answers.isEmpty() ? QString() : answers.last().value(QLatin1String(key)).toString(); }
};

// A backend whose sidecar is upload_sidecar.py, with photos and albums of every kind (#573).
// Newest first: P1..P4 and HID (Personal Library), SLIB (Shared Library), u1 (still uploading); elsewhere
// SALB (in Shared Album SH1) and GONE (Recently Deleted). Albums: TRIP (with P4), INNER inside folder FOLD.
// Shared Albums: SH1, which takes no posts of the user, and PARTY, which does (#632).
struct AlbumRig {
    QTemporaryDir dir;
    chitra::Backend::Options opts;
    // Before backend, which outlives them: answers to a write still under way come as it stops.
    QStringList said; // every notice and error, in order
    int asked = 0;    // how often the sheet came up
    std::unique_ptr<chitra::Backend> backend;

    QString dbPath() const { return QDir(opts.dataDir).filePath("catalog.db"); }
    bool start(const QByteArray &mode = {}, const QByteArray &extraSql = {}, bool writes = true) {
        opts = backendOptions(dir);
        const QString script = dir.filePath("upload.py");
        if (!QDir().mkpath(opts.dataDir))
            return false;
        {
            chitra::CatalogDb db(dbPath());
            if (!db.open())
                return false;
        }
        qputenv("CHITRA_TEST_SYNC_SRC",
                QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        const QByteArray sql =
            "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
            " ('icloud_shared', 'icloud_shared', 'Shared'), ('upload', 'upload', 'Uploads');"
            "INSERT INTO assets (source_id, asset_id, master_id, zone_name, capture_epoch_ms, local_day) VALUES"
            " ('icloud', 'P1', 'P1', 'PrimarySync', 1757678400000, 20250912),"
            " ('icloud', 'P2', 'P2', 'PrimarySync', 1757678300000, 20250912),"
            " ('icloud', 'P3', 'P3', 'PrimarySync', 1757678200000, 20250912),"
            " ('icloud', 'P4', 'P4', 'PrimarySync', 1757678100000, 20250912),"
            " ('icloud', 'HID', 'HID', 'PrimarySync', 1757678000000, 20250912),"
            " ('icloud', 'SLIB', 'SLIB', 'SharedSync-A', 1757677900000, 20250912),"
            " ('icloud_shared', 'SALB', 'SALB', '', 1757677800000, 20250912),"
            " ('upload', 'u1', 'u1', '', 1757677700000, 20250912),"
            " ('icloud', 'GONE', 'GONE', 'PrimarySync', 1757677600000, 20250912);"
            "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1 WHERE asset_id = 'GONE';"
            "INSERT INTO albums (source_id, album_id, zone_name, kind, title, parent_id) VALUES"
            " ('icloud', 'TRIP', 'PrimarySync', 'album', 'Trip', ''),"
            " ('icloud', 'FOLD', 'PrimarySync', 'folder', 'Travel', ''),"
            " ('icloud', 'INNER', 'PrimarySync', 'album', 'Inner', 'FOLD'),"
            " ('icloud_shared', 'SH1', '', 'shared', 'Family', ''),"
            " ('icloud_shared', 'PARTY', '', 'shared', 'Party', '');"
            "UPDATE albums SET can_post = 1 WHERE album_id = 'PARTY';"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES"
            " ('icloud', 'TRIP', 'P4'), ('icloud_shared', 'SH1', 'SALB');";
        if (!execSql(dbPath(), sql + extraSql)
            || !QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script)
            || !QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner)
            || !writeConfig(opts, writes ? "[icloud]\nwrites = true\n" : "[icloud]\nwrites = false\n") || !setMode(mode))
            return false;
        backend = std::make_unique<chitra::Backend>(opts, new FakeFilePicker);
        QObject::connect(backend.get(), &chitra::Backend::noticeChanged, backend.get(), [this] {
            const QString text = backend->errorMessage() + backend->noticeMessage();
            if (!text.isEmpty())
                said << text;
        });
        QObject::connect(picker(), &chitra::AlbumPicker::changed, backend.get(), [this] {
            if (picker()->asking())
                ++asked;
        });
        return true;
    }
    chitra::AlbumPicker *picker() { return backend->albumPicker(); }
    bool setMode(const QByteArray &mode) { return write(dir.filePath("upload.mode"), mode); }
    int index(const QString &key) { return backend->rowModel()->indexForKey(key.contains('|') ? key : "icloud|" + key); }
    void select(const QStringList &keys) {
        backend->clearSelection();
        for (const QString &key : keys)
            backend->toggleSelected(index(key));
    }
    // Every command that writes, as the sidecar got them.
    QList<QJsonObject> commands() const {
        QList<QJsonObject> out;
        for (const QByteArray &line : readFile(dir.filePath("upload.commands")).split('\n'))
            if (const QJsonObject o = QJsonDocument::fromJson(line).object(); !o.isEmpty())
                out << o;
        return out;
    }
    static QStringList ids(const QJsonObject &command) { return command.value("asset_ids").toVariant().toStringList(); }
    // The photos in the view, in order.
    QStringList shown() const {
        QStringList out;
        for (int i = 0; i < backend->totalCount(); ++i)
            out << backend->rowModel()->assetAt(i).value("assetId").toString();
        return out;
    }
};

// AlbumRig with something to remove: Trip also has P1..P3 and SLIB, and Family has four posts, S1..S4, all of
// which the user may remove.
struct RemovalRig : AlbumRig {
    bool start(const QByteArray &mode = {}, const QByteArray &extraSql = {}, bool writes = true) {
        return AlbumRig::start(mode,
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'TRIP', 'P1'),"
            " ('icloud', 'TRIP', 'P2'), ('icloud', 'TRIP', 'P3'), ('icloud', 'TRIP', 'SLIB');"
            "DELETE FROM album_assets WHERE asset_id = 'SALB';"
            "INSERT INTO assets (source_id, asset_id, master_id, zone_name, capture_epoch_ms, local_day)"
            " SELECT 'icloud_shared', 'S' || substr(asset_id, 2), 'S' || substr(asset_id, 2), '', capture_epoch_ms, local_day"
            " FROM assets WHERE asset_id IN ('P1', 'P2', 'P3', 'P4');"
            "INSERT INTO album_assets (source_id, album_id, asset_id, can_remove)"
            " SELECT source_id, 'SH1', asset_id, 1 FROM assets WHERE asset_id IN ('S1', 'S2', 'S3', 'S4');" + extraSql, writes);
    }
    // With that album open, which has these photos.
    bool startIn(const QString &album, const QStringList &photos, const QByteArray &mode = {}) {
        if (!start(mode) || !QTest::qWaitFor([&] {
                return backend->canAlbums() && backend->canSharedAlbums() && backend->totalCount() == 7
                    && backend->userAlbums().size() == 3 && backend->sharedAlbums().size() == 2;
            }))
            return false;
        backend->openAlbum(album == "SH1" ? "icloud_shared" : "icloud", album);
        return QTest::qWaitFor([&] { return shown() == photos; });
    }
    chitra::AlbumRemoval *removal() { return backend->albumRemoval(); }
    static QString key(const QString &id) {
        return (id.size() == 2 && id.startsWith('S') ? "icloud_shared|" : "icloud|") + id;
    }
    int index(const QString &id) { return backend->rowModel()->indexForKey(key(id)); }
    void select(const QStringList &ids) {
        backend->clearSelection();
        for (const QString &id : ids)
            backend->toggleSelected(index(id));
    }
    QString focused() const {
        return backend->rowModel()->assetAt(backend->focusedIndex()).value("assetId").toString();
    }
    // Each write the sidecar got: the command, the album and the photos.
    QStringList sent() const {
        QStringList out;
        for (const QJsonObject &c : commands())
            out << QStringLiteral("%1 %2 %3").arg(c.value("cmd").toString(), c.value("album_id").toString(), ids(c).join(','));
        return out;
    }
    // iCloud's answer to a removal that "remove_holds" keeps waiting.
    void answer() {
        QVERIFY(setMode(""));
        backend->refreshNow();
    }
};

// #481: the index is made and kept up to date without a word from the user. A library of six photos
// with thumbnails, iCloud connected unless a test says otherwise, and the stand-in worker.
struct AutoIndexed {
    QTemporaryDir dir;
    chitra::Backend::Options opts = backendOptions(dir);
    std::unique_ptr<SearchWorker> worker;
    std::unique_ptr<chitra::Backend> backend;

    bool init(bool online = true, bool images = true) {
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 3, 2);
        if (!QDir().mkpath(opts.dataDir) || !QDir().mkpath(power("AC")) || !seedICloudCatalog(dbPath, rows) || !plugIn(true))
            return false;
        if (images && !execSql(dbPath, "INSERT INTO cache_entries (cache_key, tier, rel_path) "
                                       "SELECT thumb_checksum, 'thumb', 'thumbs/' || thumb_checksum FROM masters;"))
            return false;
        worker = std::make_unique<SearchWorker>(opts.dataDir);
        worker->removeIndex();
        worker->build({QJsonObject{{"event", "done"}}, fetched(1)});
        opts.program = SearchWorker::program(opts.dataDir);
        opts.autoIndex = true;
        opts.powerSupplies = power();
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        opts.autoStartICloud = online;
        return !opts.syncExecutable.isEmpty();
    }
    QString power(const char *supply = "") const { return dir.filePath(QStringLiteral("power/%1").arg(supply)); }
    // Unplugged, the battery is low unless a test says otherwise.
    bool plugIn(bool on, int percent = 10) {
        return QDir().mkpath(power("BAT0")) && write(power("AC/type"), "Mains\n") && write(power("AC/online"), on ? "1\n" : "0\n")
            && write(power("BAT0/type"), "Battery\n") && write(power("BAT0/status"), on ? "Charging\n" : "Discharging\n")
            && write(power("BAT0/capacity"), QByteArray::number(percent) + '\n');
    }
    void start() {
        backend.reset();
        backend = std::make_unique<chitra::Backend>(opts, nullptr);
    }
    // For a test of what is downloaded: without iCloud the first pass ends early, and uses up an answer of
    // the worker's. So that waits until iCloud is connected.
    bool startConnected() {
        worker->hold(true);
        start();
        const bool connected = QTest::qWaitFor([&] { return backend->authState() == "authenticated"; }, kWorkerMs);
        worker->hold(false);
        return connected;
    }
    QString state() const;
    QStringList asked() const { return worker->asked().replaceInStrings(QRegularExpression("^status .*"), "status"); }
    // Through the next sync, and what it leads to.
    bool sync();
    // What a run ends with that downloaded photos: `read` of them could be looked at.
    static QJsonObject fetched(int read, const char *outcome = "done") {
        return {{"event", "fetch_done"}, {"outcome", outcome}, {"faces_read", read}};
    }
    static QJsonObject status(int faces, int text, int local = 0) {
        return {{"index", "ok"}, {"provider", "cpu"}, {"pending", local},
                {"faces", QJsonObject{{"waiting", faces}, {"needs_larger", faces}}},
                {"text", QJsonObject{{"waiting", text}, {"needs_larger", text}}}};
    }
};

// Stands in for a grid tile (see ThumbWatchers).
class ThumbTile : public QObject {
    Q_OBJECT
public:
    int arrivals = 0;
    int graceExpired = 0;
    Q_INVOKABLE void thumbArrived() { ++arrivals; }
    Q_INVOKABLE void onGraceExpired() { ++graceExpired; }
};

} // namespace chitra_test

using namespace chitra_test;


// What every class of the suite inherits, so each is set up the same way.
class ChitraTestBase : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        letNewChildrenBeStopped();
        qunsetenv("CHITRA_MCP_MAX_READ_MB"); // whoever runs the suite may have one: servers here don't
    }
};
