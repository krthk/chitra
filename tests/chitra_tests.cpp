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

#include "autoindex.h"
#include "backend.h"
#include "exifreader.h"
#include "infopanel.h"
#include "maptileprovider.h"
#include "catalogloader.h"
#include "heropicker.h"
#include "cachelimit.h"
#include "config.h"
#include "cachemanager.h"
#include "catalogdb.h"
#include "dragout.h"
#include "gridlayout.h"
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
#include "regions.h"
#include "mapcontroller.h"
#include "maptileprovider.h"
#include "memorytuning.h"
#include "photorowmodel.h"
#include "regiondecoder.h"
#ifdef CHITRA_HAVE_LIBHEIF
#include <libheif/heif.h>
#endif
#include "thumbimageprovider.h"
#include "uploadcontroller.h"
#include "thumbnailcap.h"
#include "previewpreparation.h"
#include "singleinstance.h"
#include "theme.h"
#include "translator.h"

#include "fixture_assets.h"
#include "search_worker.h"
#include "indexjob.h"

#include <sqlite3.h>

#include <algorithm>
#include <limits>
#include <new>
#include <vector>

extern "C" int chitraBadAllocThrows(); // tests/throw_trace.cpp

// External non-inlined symbol so -rdynamic + dladdr reliably resolve it in Debug backtraces.
extern "C" __attribute__((noinline)) void chitraTestBlockingGuiOperation(unsigned long ms) {
    QThread::msleep(ms);
}

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

bool writeTestImage(const QString &path, const QColor &color, int w = 32, int h = 24,
                    QColorSpace::NamedColorSpace cs = QColorSpace::SRgb) {
    QImage img(w, h, QImage::Format_RGBA8888);
    img.setColorSpace(QColorSpace(cs));
    img.fill(color);
    return img.save(path);
}

QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// F0.8c thumbnail cap fixture: 5 iCloud photos per year in 2026 (the newest year),
// 2025, 2024 and 2023, one per day, each with a 1000-byte cached thumbnail; plus an
// orphan thumbnail, a display image, an original, and a thumb row whose rel_path
// points at the original (which eviction must never remove). Returns thumb paths by
// asset id ("orphan", "display", "original" and "evil" too).
QHash<QString, QString> seedCapLibrary(const QString &dataDir, const QString &cacheDir) {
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

qint64 scalarInt(const QString &dbPath, const QByteArray &sql) {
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

int catalogRows(const QString &dbPath, const char *table) {
    return int(scalarInt(dbPath, QByteArray("SELECT COUNT(*) FROM ") + table + ";"));
}

// Requests an image and waits until the response finishes.
std::unique_ptr<QQuickImageResponse> requestImage(QQuickAsyncImageProvider *provider, const QString &id,
                                                  const QSize &size) {
    std::unique_ptr<QQuickImageResponse> response(provider->requestImageResponse(id, size));
    QSignalSpy finished(response.get(), &QQuickImageResponse::finished);
    if (finished.isEmpty())
        finished.wait(5000);
    return response;
}

// Runs before main() when CHITRA_TEST_ALLOCATOR_PROBE is set, in a process with a
// fresh heap: frees an 8 MiB block (raising glibc's dynamic mmap threshold), then
// exits 0 if a 4 MiB block still gets its own mapping, 1 if it came from the heap.
const int allocatorProbe = [] {
    const char *mode = getenv("CHITRA_TEST_ALLOCATOR_PROBE");
    if (!mode)
        return 0;
    if (strcmp(mode, "tuned") == 0)
        chitra::memory::tuneAllocator();
    auto *big = static_cast<char *>(malloc(8 << 20));
    memset(big, 1, 8 << 20);
    asm volatile("" : : "r"(big) : "memory");
    free(big);
    const size_t before = mallinfo2().hblks;
    auto *block = static_cast<char *>(malloc(4 << 20));
    memset(block, 1, 4 << 20);
    asm volatile("" : : "r"(block) : "memory");
    const size_t during = mallinfo2().hblks;
    free(block);
    _exit(during == before + 1 ? 0 : 1);
}();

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
    void saveFile(const QString &, const QString &) override {
        ++saveRequests;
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

chitra::Backend::Options backendOptions(const QTemporaryDir &dir) {
    chitra::Backend::Options opts;
    opts.dataDir = dir.filePath("data");
    opts.cacheDir = dir.filePath("cache");
    opts.sessionDir = dir.filePath("sess");
    opts.configPath = dir.filePath("config/chitra/config.toml");
    opts.handoutDir = dir.filePath("handout");
    opts.autoStartICloud = false;
    return opts;
}

// Replaces the config.toml the next Backend made from opts reads, as a user would.
bool writeConfig(const chitra::Backend::Options &opts, const QByteArray &toml) {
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
            "    elif cmd == 'shutdown':\n"
            "        break\n")))
            return false;
        if (!QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
            return false;
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        opts.portalService = portalService;
        opts.openUrl = openUrl;
        if (!QDir().mkpath(opts.handoutDir))
            return false;
        backend = std::make_unique<chitra::Backend>(opts, &picker);
        return backend->totalCount() == 7 && waitForAuth("authenticated");
    }

    QString control() const { return dir.filePath("control"); }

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

    ~DownloadHarness() {
        if (backend && provider)
            backend->detachImageProvider();
    }

    // auth: what the sidecar answers auth_resume with ("resuming": nothing yet); empty: no sidecar.
    bool init(const QString &auth) {
        if (!QDir(dir.path()).mkpath("data") || !QDir(dir.path()).mkpath("cache"))
            return false;
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0})
                || !db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}))
                return false;
            qint64 capture = 1760000010000LL;
            auto make = [&](const QString &source, const QString &id, const QString &file, bool video) {
                chitra::LightAsset a;
                a.sourceId = source;
                a.assetId = id;
                a.filename = file;
                a.flags = video ? chitra::FlagVideo : chitra::FlagNone;
                a.captureEpochMs = capture--;
                a.localDay = 20251009;
                a.width = 8;
                a.height = 8;
                return a;
            };
            // Grid order, newest first: 0 lib-cached, 1 lib-photo, 2 lib-video.
            if (!fixtures::seedAssets(db, "icloud", {make("icloud", "lib-cached", "CACHED.PNG", false),
                                                     make("icloud", "lib-photo", "PHOTO.PNG", false),
                                                     make("icloud", "lib-video", "CLIP.MOV", true)})
                // Album order: 0 sh-photo, 1 sh-video.
                || !fixtures::seedAssets(db, "icloud_shared", {make("icloud_shared", "sh-photo", "SHARED.PNG", false),
                                                               make("icloud_shared", "sh-video", "SHARED.MOV", true)})
                || !db.upsertAlbum({"icloud_shared", "sh-album", "SharedStream:sh-album", "shared", "Hike", "", 0,
                                    true, "sh-photo", 2})
                || !db.replaceAlbumAssets("icloud_shared", "sh-album", {"sh-photo", "sh-video"}))
                return false;
            QImage pixel(8, 8, QImage::Format_RGB32);
            pixel.fill(Qt::blue);
            QByteArray png;
            QBuffer buf(&png);
            if (!buf.open(QIODevice::WriteOnly) || !pixel.save(&buf, "PNG") || !write(dir.filePath("pixel.png"), png))
                return false;
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            if (cache.storeBytes("icloud|lib-cached", chitra::CacheTier::Display, "png", png).isEmpty()
                || cache.storeBytes("icloud|lib-cached", chitra::CacheTier::Original, "png", png).isEmpty())
                return false;
        }
        chitra::Backend::Options opts = backendOptions(dir);
        if (!auth.isEmpty()) {
            const QString fakeSync = dir.filePath("fake-sync");
            if (!write(control(), "") || !write(dir.filePath("auth"), auth.toUtf8()) || !write(fakeSync, QByteArray(
                "#!/usr/bin/env python3\n"
                "import json, shutil, sys, threading, time\n"
                "from pathlib import Path\n"
                "args = sys.argv[1:]\n"
                "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
                "here = Path(__file__).parent\n"
                "def emit(obj):\n"
                "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
                "    sys.stdout.flush()\n"
                "def act(cmd, *rest):\n"
                "    if cmd == 'ready':\n"
                "        source, aid, tier = rest\n"
                "        rel = tier + '/dd/ee/' + aid + '.png'\n"
                "        p = cache_dir / rel\n"
                "        p.parent.mkdir(parents=True, exist_ok=True)\n"
                "        shutil.copyfile(here / 'pixel.png', p)\n"
                "        emit({'event': 'asset_ready', 'source_id': source, 'asset_id': aid, 'tier': tier,\n"
                "              'cache_key': source + '|' + aid, 'rel_path': rel})\n"
                "    elif cmd == 'auth':\n"
                "        emit({'event': 'auth_state', 'state': rest[0], 'apple_id': 'test@example.com', 'hint': ''})\n"
                "def follow():\n"
                "    with (here / 'control').open() as f:\n"
                "        while True:\n"
                "            line = f.readline()\n"
                "            if line:\n"
                "                act(*line.split())\n"
                "            else:\n"
                "                time.sleep(0.01)\n"
                "for line in sys.stdin:\n"
                "    with (here / 'commands').open('a') as log:\n"
                "        log.write(line)\n"
                "    msg = json.loads(line)\n"
                "    cmd = msg.get('cmd')\n"
                "    if cmd == 'hello':\n"
                "        threading.Thread(target=follow, daemon=True).start()\n"
                "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True, 'video_streaming': True})\n"
                "    elif cmd == 'auth_resume':\n"
                "        state = (here / 'auth').read_text().strip()\n"
                "        if state != 'resuming':\n"
                "            act('auth', state)\n"
                "    elif cmd == 'open_video':\n"
                "        aid = msg.get('asset_id')\n"
                "        emit({'event': 'video_stream_failed', 'request_id': msg.get('request_id'),\n"
                "              'source_id': 'icloud_shared' if aid.startswith('sh-') else 'icloud', 'asset_id': aid})\n"
                "    elif cmd == 'shutdown':\n"
                "        break\n")))
                return false;
            if (!QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
                return false;
            opts.autoStartICloud = true;
            opts.syncExecutable = fakeSync;
        }
        backend = std::make_unique<chitra::Backend>(opts, &picker);
        provider.reset(backend->createImageProvider());
        backend->setDragLauncher([this](const QList<QUrl> &, const QImage &) { ++dragLaunches; });
        if (backend->totalCount() != 3)
            return false;
        // "resuming" is the state before the sidecar has even started: wait until it reads commands.
        return auth.isEmpty()
            || (waitForAuth(auth) && QTest::qWaitFor([&] {
                   return readFile(dir.filePath("commands")).contains("auth_resume");
               }, 5000));
    }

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
    std::unique_ptr<QQuickImageResponse> image(const QString &tier, const QString &key) {
        return std::unique_ptr<QQuickImageResponse>(provider->requestImageResponse(
            tier + "/" + QString::fromUtf8(QUrl::toPercentEncoding(key)), QSize(8, 8)));
    }
};

bool finishes(QQuickImageResponse *response) {
    QSignalSpy finished(response, &QQuickImageResponse::finished);
    return !finished.isEmpty() || finished.wait(5000);
}

QStringList filesIn(const QString &folder) {
    QStringList out;
    for (const QString &name : QDir(folder).entryList(QDir::Files, QDir::Name))
        out << name + "=" + QString::fromUtf8(readFile(folder + "/" + name));
    return out;
}

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\ncat '" + directory.toUtf8() + "/response.json'\necho >> '"
                       + directory.toUtf8() + "/calls'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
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

int dayNumber(const QDate &d) { return d.year() * 10000 + d.month() * 100 + d.day(); }

// perDay photos on each of `days` days counting back from `newest`, newest first.
QVector<SyncRow> syncRows(const QString &prefix, const QDate &newest, int days, int perDay) {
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
QByteArray syncUpsertSql(const QVector<SyncRow> &rows) {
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

QString described(const chitra::SearchQuery &query) {
    QStringList parts;
    for (const chitra::SearchChip &chip : query.chips) {
        parts << (chip.kind == chitra::SearchChip::Person ? "person(" + chip.names.join('|') + ')'
                  : chip.kind == chitra::SearchChip::Date ? QStringLiteral("date(%1-%2)").arg(chip.firstDay).arg(chip.lastDay)
                                                          : "words(" + chip.label + ')');
    }
    if (!query.text.isEmpty())
        parts << "text(" + query.text + ')';
    return parts.join(' ');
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

bool execSql(const QString &dbPath, const QByteArray &sql) {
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
bool seedICloudCatalog(const QString &dbPath, const QVector<SyncRow> &rows) {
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
QString writeBatchSidecar(const QTemporaryDir &dir, const QString &dbPath, bool idleFirst = false) {
    const QString mock = dir.filePath("mock_sidecar.py");
    const QString launcher = dir.filePath("chitra-sync");
    const auto executable = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
    const bool ok = write(mock, QByteArray(
        "#!/usr/bin/env python3\n"
        "import json, os, sqlite3, sys\n"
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
        "    elif cmd == 'shutdown':\n"
        "        break\n"))
        && QFile::setPermissions(mock, executable)
        && write(launcher, ("#!/bin/bash\nexec python3 '" + mock + "' --db '" + dbPath + "' --batches '"
                            + dir.path() + (idleFirst ? "' --idle-first" : "'") + " \"$@\"\n").toUtf8())
        && QFile::setPermissions(launcher, executable);
    return ok ? launcher : QString();
}


// Every row as text (header: day/count; tile row: day/start and each photo's key and flags),
// to compare an incrementally updated model with one built from scratch.
QStringList modelRows(const chitra::PhotoRowModel &m) {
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
            const QVariantMap tile = t.toMap();
            line += ' ' + tile.value("compositeKey").toString() + (tile.value("isFavorite").toBool() ? "*" : "")
                + '@' + QString::number(tile.value("flatIndex").toInt());
        }
        out << line;
    }
    return out;
}

QStringList referenceRows(const QVector<chitra::LightAsset> &assets, int columns) {
    chitra::PhotoRowModel ref;
    ref.setColumns(columns);
    ref.setAssets(assets);
    return modelRows(ref);
}

chitra::LightAsset lightAsset(const QString &id, int localDay, qint64 captureMs, bool favorite = false) {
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
bool seedPhotoFiles(const QString &dataDir, const QStringList &paths) {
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
void sortGridOrder(QVector<chitra::LightAsset> &assets) {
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
constexpr double kLayoutBlowupGuardMs = 50.0;

QStringList shortcutKeys(QQuickItem *rows) {
    QStringList keys;
    const QVariant model = rows->property("model");
    const QVariantList entries = model.canConvert<QJSValue>() ? model.value<QJSValue>().toVariant().toList() : model.toList();
    for (const QVariant &entry : entries)
        keys << entry.toMap().value("keys").toString();
    return keys;
}

} // namespace

// Smooth gradients plus a blue block, so a wrongly oriented or shifted region shows.
QImage zoomPattern(int w, int h) {
    QImage img(w, h, QImage::Format_RGB32);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            img.setPixelColor(x, y, QColor(x * 255 / (w - 1), y * 255 / (h - 1), (x < w / 3 && y < h / 2) ? 220 : 40));
    return img;
}

double meanAbsDiff(const QImage &a, const QImage &b) {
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
bool writeHeifGrid(const QString &path, const QList<QColor> &colors, int tile, heif_orientation orientation,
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
QByteArray jpegWithExifOrientation(const QByteArray &jpeg, int orientation) {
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
QByteArray iphoneExifTiff(bool littleEndian) {
    TiffWriter w{littleEndian};
    return w.build({w.ascii(0x010F, "Apple"), w.ascii(0x0110, "iPhone 16 Pro")},
                   {w.rational(0x829A, 1, 120), w.rational(0x829D, 178, 100), w.shortValue(0x8827, 80),
                    w.rational(0x9204, -1, 3, true), w.rational(0x920A, 6765, 1000), w.shortValue(0xA405, 24),
                    w.ascii(0xA434, "iPhone 16 Pro back triple camera 6.765mm f/1.78")});
}

QByteArray jpegWithApp1(const QByteArray &jpeg, const QByteArray &tiff) {
    QByteArray payload = QByteArray("Exif\0\0", 6) + tiff;
    QByteArray app1("\xff\xe1", 2);
    const quint16 len = quint16(payload.size() + 2);
    app1.append(char(len >> 8));
    app1.append(char(len & 0xff));
    return jpeg.left(2) + app1 + payload + jpeg.mid(2);
}

QByteArray tinyJpeg() {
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
                                             QTime(12, 0), Qt::UTC).toMSecsSinceEpoch();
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
        opts.syncExecutable = wrapper;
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

namespace {

namespace cliq = chitra::query;

// A small catalog with every case `chitra search` has to tell apart (#18). Returns false
// with the SQLite message on stderr.
bool writeCliCatalog(const QString &dataDir) {
    const QString dbPath = QDir(dataDir).filePath(QStringLiteral("catalog.db"));
    {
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

QStringList cliIds(const QJsonObject &result) {
    QStringList ids;
    for (const QJsonValue &asset : result.value(QStringLiteral("assets")).toArray())
        ids << asset.toObject().value(QStringLiteral("id")).toString();
    return ids;
}

// "key:count:favorites" per group, in order.
QStringList cliGroups(const QJsonObject &result) {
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

} // namespace

// A backend whose sidecar is upload_sidecar.py, with photos P1 and P2 to propose.
struct ProposalRig {
    QTemporaryDir dir;
    chitra::Backend::Options opts;
    std::unique_ptr<chitra::Backend> backend;
    QList<QJsonObject> answers;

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
        opts.syncExecutable = script;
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
    void propose() {
        backend->albumProposal()->propose("Trip", {"P1", "P2"}, {}, [this](const QString &json) {
            answers << QJsonDocument::fromJson(json.toUtf8()).object();
        });
    }
    QString last(const char *key) const { return answers.isEmpty() ? QString() : answers.last().value(QLatin1String(key)).toString(); }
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
    bool plugIn(bool on) {
        return QDir().mkpath(power("BAT0")) && write(power("AC/type"), "Mains\n") && write(power("AC/online"), on ? "1\n" : "0\n")
            && write(power("BAT0/type"), "Battery\n") && write(power("BAT0/status"), on ? "Charging\n" : "Discharging\n");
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
    QString state() const { return backend->autoIndex()->state(); }
    QStringList asked() const { return worker->asked().replaceInStrings(QRegularExpression("^status .*"), "status"); }
    // Through the next sync, and what it leads to.
    bool sync() {
        QSignalSpy changed(backend.get(), &chitra::Backend::syncChanged);
        backend->refreshNow();
        if (!QTest::qWaitFor([&] { return changed.size() > 1 && backend->syncPhase() == "idle"; }, kWorkerMs))
            return false;
        return QTest::qWaitFor([&] { return !backend->autoIndex()->isBusy(); }, kWorkerMs);
    }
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

class ChitraTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        letNewChildrenBeStopped();
        qunsetenv("CHITRA_MCP_MAX_READ_MB"); // whoever runs the suite may have one: servers here don't
    }

    void appIconDrawsTheLotusWithQtSvg() {
        // main.cpp's fallback window icon, drawn by qt6-svg's icon engine: the renderer
        // Omarchy's shell draws app icons with too. Points from share/chitra.svg's geometry.
        const QIcon icon(":/chitra.svg");
        QVERIFY(!icon.isNull());
        const QImage image = icon.pixmap(QSize(512, 512)).toImage().convertToFormat(QImage::Format_ARGB32);
        QCOMPARE(image.size(), QSize(512, 512));
        const auto near = [&](QPoint at, QColor want) {
            const QColor got = image.pixelColor(at);
            return got.alpha() == 255 && std::abs(got.red() - want.red()) <= 12
                && std::abs(got.green() - want.green()) <= 12 && std::abs(got.blue() - want.blue()) <= 12;
        };
        QVERIFY(near({256, 100}, QColor(241, 150, 125)));  // a front petal
        QVERIFY(near({153, 153}, QColor(236, 183, 172)));  // a paler petal behind
        QVERIFY(near({122, 122}, QColor(242, 147, 120)));  // its rim, at the tip
        QVERIFY(near({256, 170}, QColor(24, 20, 20)));     // the iris's dark rim
        QVERIFY(near({296, 226}, QColor(241, 210, 158)));  // its pale blades
        QVERIFY(near({216, 286}, QColor(241, 210, 158)));
        QVERIFY(near({256, 256}, QColor(24, 20, 20)));     // and its opening
        for (const QPoint outside : {QPoint(10, 10), QPoint(420, 92), QPoint(256, 500)})
            QCOMPARE(image.pixelColor(outside).alpha(), 0);
        // Still a flower with a center at taskbar size, not an empty or blurred square.
        const QImage small = icon.pixmap(QSize(16, 16)).toImage().convertToFormat(QImage::Format_ARGB32);
        QCOMPARE(small.size(), QSize(16, 16));
        QCOMPARE(small.pixelColor(0, 0).alpha(), 0);
        QVERIFY(small.pixelColor(8, 8).lightness() < 100);  // dark heart
        for (const QPoint petal : {QPoint(8, 3), QPoint(3, 8)})
            QVERIFY(small.pixelColor(petal).alpha() == 255 && small.pixelColor(petal).red() > 200);
    }

    void cliRecognizesHeadlessCommands() {
        char prog[] = "chitra";
        char probe[] = "probe";
        char help[] = "--help";
        char ver[] = "--version";
        char other[] = "open";

        char *guiArgs[] = {prog};
        QVERIFY(!cli::isCliInvocation(1, guiArgs));

        char *openArgs[] = {prog, other};
        QVERIFY(!cli::isCliInvocation(2, openArgs));

        char *probeArgs[] = {prog, probe};
        QVERIFY(cli::isCliInvocation(2, probeArgs));

        char *helpArgs[] = {prog, help};
        QVERIFY(cli::isCliInvocation(2, helpArgs));

        char *verArgs[] = {prog, ver};
        QVERIFY(cli::isCliInvocation(2, verArgs));

        char config[] = "config";
        char *configArgs[] = {prog, config};
        QVERIFY(cli::isCliInvocation(2, configArgs));

        // Window flags (#178), not unknown options.
        char demo[] = "--demo";
        char signIn[] = "--sign-in";
        char *demoArgs[] = {prog, demo};
        QVERIFY(!cli::isCliInvocation(2, demoArgs));
        char *signInArgs[] = {prog, signIn};
        QVERIFY(!cli::isCliInvocation(2, signInArgs));

        for (const char *name : {"search", "info", "albums", "people", "stats", "index", "export", "show"}) {
            QByteArray command(name);
            char *args[] = {prog, command.data()};
            QVERIFY2(cli::isCliInvocation(2, args), name);
        }
        // Files to upload, even ones that share a command's name.
        for (const char *name : {"./search", "/tmp/stats", "info.jpg", "./export", "show.jpg", "chitra:show/icloud%7Ca1"}) {
            QByteArray path(name);
            char *args[] = {prog, path.data()};
            QVERIFY2(!cli::isCliInvocation(2, args), name);
        }
    }

    void cliSearchFiltersAndPaging() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto find = [&](const cliq::Filters &filters, cliq::Page page = {}) {
            QString failure;
            const QJsonObject result = catalog.search(filters, page, &failure);
            if (!failure.isEmpty())
                qWarning("%s", qPrintable(failure));
            return result;
        };
        const auto ids = [&](const std::function<void(cliq::Filters &)> &set) {
            cliq::Filters filters;
            set(filters);
            return cliIds(find(filters));
        };

        const QStringList everything{"a2", "a1", "a3", "a4", "east", "west"};
        QCOMPARE(ids([](auto &) {}), everything);

        // Dates are the photo's own day: a1 was taken on 9 March UTC.
        QCOMPARE(ids([](auto &f) { f.from = QDate(2024, 3, 10); }), (QStringList{"a2", "a1"}));
        QCOMPARE(ids([](auto &f) { f.to = QDate(2024, 3, 9); }), (QStringList{"a3", "a4", "east", "west"}));
        QCOMPARE(ids([](auto &f) { f.from = QDate(2023, 7, 1); f.to = QDate(2024, 3, 10); }),
                 (QStringList{"a1", "a3"}));

        QCOMPARE(ids([](auto &f) { f.favorite = true; }), (QStringList{"a1", "a3"}));
        QCOMPARE(ids([](auto &f) { f.kind = "video"; }), QStringList{"a2"});
        QCOMPARE(ids([](auto &f) { f.kind = "videos"; }), QStringList{"a2"});
        QCOMPARE(ids([](auto &f) { f.kind = "photo"; }), (QStringList{"a1", "a3", "a4", "east", "west"}));
        QCOMPARE(ids([](auto &f) { f.kind = "screenshot"; }), QStringList{"a3"});
        QCOMPARE(ids([](auto &f) { f.kind = "panorama"; }), QStringList{"a4"});

        QCOMPARE(ids([](auto &f) { f.camera = "iphone 15"; }), (QStringList{"a1", "a3"}));
        QCOMPARE(ids([](auto &f) { f.camera = "apple iphone"; }), (QStringList{"a1", "a3"}));
        QCOMPARE(ids([](auto &f) { f.camera = "leica"; }), QStringList());
        QCOMPARE(ids([](auto &f) { f.lens = "35MM"; }), QStringList{"a2"});
        QCOMPARE(ids([](auto &f) { f.camera = "apple"; f.lens = "back"; }), QStringList{"a1"});

        QCOMPARE(ids([](auto &f) { f.near = cliq::LatLon{48.857, 2.352}; f.radiusKm = 5; }), QStringList{"a1"});
        QCOMPARE(ids([](auto &f) { f.near = cliq::LatLon{48.857, 2.352}; }), (QStringList{"a1", "a3"}));
        // The very edge of the circle, 24.99 km away in each direction; 25.01 km is outside.
        for (const double lat : {0.0, 60.0, 84.0}) {
            const double dLat = 24.99 / 6371.0 * 180.0 / M_PI;
            const double dLon = 2 * std::asin(std::sin(24.99 / 6371.0 / 2) / std::cos(lat * M_PI / 180.0)) * 180.0 / M_PI;
            for (const QPointF off : {QPointF(0, dLat), QPointF(0, -dLat), QPointF(dLon, 0), QPointF(-dLon, 0)}) {
                QVERIFY(execSql(dir.filePath("catalog.db"),
                                QStringLiteral("UPDATE assets SET latitude=%1, longitude=%2 WHERE asset_id='a4'")
                                    .arg(lat + off.y(), 0, 'f', 9).arg(20 + off.x(), 0, 'f', 9).toUtf8()));
                QCOMPARE(ids([&](auto &f) { f.near = cliq::LatLon{lat, 20}; f.radiusKm = 25; }), QStringList{"a4"});
                QCOMPARE(ids([&](auto &f) { f.near = cliq::LatLon{lat, 20}; f.radiusKm = 24.98; }), QStringList());
            }
        }
        // The easternmost point of a circle is nearer the pole than its center.
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "UPDATE assets SET latitude=89.0, longitude=109.0 WHERE asset_id='a4'"));
        QCOMPARE(ids([](auto &f) { f.near = cliq::LatLon{88.0, 20}; f.radiusKm = 249; }), QStringList{"a4"});
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "UPDATE assets SET latitude=NULL, longitude=NULL WHERE asset_id='a4'"));
        // Inside the bounding box, outside the circle.
        QCOMPARE(ids([](auto &f) { f.near = cliq::LatLon{48.957, 2.502}; f.radiusKm = 14; }), QStringList());
        QCOMPARE(ids([](auto &f) { f.near = cliq::LatLon{-17.0, 180.0}; }), (QStringList{"east", "west"}));
        // Paris is a département of its own, so Versailles isn't in it.
        QCOMPARE(ids([](auto &f) { f.place = "Paris"; }), QStringList{"a1"});
        QCOMPARE(ids([](auto &f) { f.place = "London"; }), QStringList{"a2"});

        QCOMPARE(ids([](auto &f) { f.library = chitra::Library::Personal; }),
                 (QStringList{"a2", "a1", "a4", "east", "west"}));
        QCOMPARE(ids([](auto &f) { f.library = chitra::Library::Shared; }), QStringList{"a3"});

        // All together.
        cliq::Filters all;
        all.from = QDate(2023, 1, 1);
        all.to = QDate(2024, 12, 31);
        all.kind = "photo";
        all.favorite = true;
        all.camera = "apple";
        all.lens = "pro";
        all.place = "Paris";
        all.album = "Trip";
        QCOMPARE(cliIds(find(all)), QStringList{"a1"});

        cliq::Page page;
        page.limit = 2;
        page.offset = 1;
        QJsonObject result = find({}, page);
        QCOMPARE(cliIds(result), (QStringList{"a1", "a3"}));
        QCOMPARE(result.value("total").toInt(), 6);
        QCOMPARE(result.value("limit").toInt(), 2);
        QCOMPARE(result.value("offset").toInt(), 1);
        page.offset = 6;
        result = find({}, page);
        QCOMPARE(cliIds(result), QStringList());
        QCOMPARE(result.value("total").toInt(), 6);

        const QJsonObject a1 = find({}, cliq::Page{1, 1, false}).value("assets").toArray().first().toObject();
        QCOMPARE(a1.value("captured").toString(), QStringLiteral("2024-03-10T05:00:00+09:00"));
        QCOMPARE(a1.value("kind").toArray(), QJsonArray{"photo"});
        QCOMPARE(a1.value("place").toString(), QStringLiteral("Paris"));
        QVERIFY(!a1.contains("latitude") && !a1.contains("longitude") && !a1.contains("duration_s"));
        const QJsonObject a2 = find({}, cliq::Page{1, 0, true}).value("assets").toArray().first().toObject();
        QCOMPARE(a2.value("duration_s").toDouble(), 12.5);
        QCOMPARE(a2.value("latitude").toDouble(), 51.507);

        cliq::Filters unknown;
        unknown.place = "Zzyzxqq";
        QVERIFY(catalog.search(unknown, {}, &error).isEmpty());
        QVERIFY2(error.contains("Zzyzxqq"), qPrintable(error));
    }

    // The real outlines against well-known places.
    void regionsAtLandmarks_data() {
        QTest::addColumn<double>("lat");
        QTest::addColumn<double>("lon");
        QTest::addColumn<QString>("where"); // "country/state", "country" (any state) or ""
        const auto row = [](const char *name, double lat, double lon, const char *where) {
            QTest::newRow(name) << lat << lon << QString::fromUtf8(where);
        };
        row("Eiffel Tower", 48.8584, 2.2945, "France/Paris");
        row("Geneva", 46.2044, 6.1432, "Switzerland/Geneva");
        row("Annemasse", 46.1934, 6.2342, "France");
        row("Strasbourg cathedral", 48.5819, 7.7510, "France");
        row("Kehl town hall", 48.5740, 7.8150, "Germany");
        // Natural Earth draws the Vatican as a token 100 m wide, just north of the basilica.
        row("Vatican", 41.9032, 12.4534, "Vatican");
        row("Colosseum", 41.8902, 12.4922, "Italy");
        row("San Marino", 43.9356, 12.4473, "San Marino");
        row("Monaco casino", 43.7392, 7.4273, "Monaco");
        row("Nice", 43.7009, 7.2683, "France");
        row("Maseru", -29.3100, 27.4800, "Lesotho");
        row("Thabana Ntlenyana", -29.4670, 29.2680, "Lesotho");
        row("Bloemfontein", -29.1183, 26.2249, "South Africa/Free State");
        row("Iolani Palace", 21.3067, -157.8588, "United States/Hawaii");
        row("Anchorage", 61.2176, -149.8997, "United States/Alaska");
        row("Attu Island", 52.9000, 172.9000, "United States/Alaska");
        row("Anadyr", 64.7337, 177.4968, "Russia");
        row("Uelen", 66.1590, -169.8090, "Russia");
        row("Male", 4.1755, 73.5093, "Maldives");
        row("Suva", -18.1416, 178.4419, "Fiji");
        row("Taveuni, east of 180", -16.8500, -179.9700, "Fiji");
        row("Pitcairn", -25.0667, -130.1000, "Pitcairn Is.");
        row("Nauru", -0.5228, 166.9315, "Nauru");
        row("Kansas City, Missouri", 39.0997, -94.5786, "United States/Missouri");
        row("Kansas City, Kansas", 39.1141, -94.6275, "United States/Kansas");
        row("White House", 38.8977, -77.0365, "United States/District of Columbia");
        row("Space Needle", 47.6205, -122.3493, "United States/Washington");
        row("Taj Mahal", 27.1751, 78.0421, "India/Uttar Pradesh");
        row("Golden Temple", 31.6200, 74.8765, "India/Punjab");
        row("Badshahi Mosque", 31.5881, 74.3107, "Pakistan/Punjab");
        row("Tbilisi", 41.7151, 44.8271, "Georgia/Tbilisi");
        row("Santa Monica Pier", 34.0082, -118.4998, "United States/California");
        row("700 m off Nice", 43.6880, 7.2683, "France");
        row("5 km off Miami Beach", 25.7900, -80.0800, "United States/Florida");
        row("South Pole", -90.0, 0.0, "Antarctica");
        row("Mid-Pacific", -45.0, -130.0, "");
        row("Mid-Atlantic", 30.0, -40.0, "");
        row("60 km off Nice", 43.1500, 7.4000, "");
        row("Null Island", 0.0, 0.0, "");
        row("North Pole", 90.0, 0.0, "");
        row("no such latitude", 91.0, 0.0, "");
        row("not a number", qQNaN(), 0.0, "");
    }

    void regionsAtLandmarks() {
        QFETCH(double, lat);
        QFETCH(double, lon);
        QFETCH(QString, where);
        static chitra::Regions regions;
        const chitra::Regions::Location at = regions.at(lat, lon);
        const QString country = regions.region(at.country).name, state = regions.region(at.state).name;
        QCOMPARE(where.contains('/') ? country + '/' + state : country, where);
        for (const int id : {at.country, at.state}) {
            if (id < 0)
                continue;
            QVERIFY(regions.contains(id, lat, lon));
            // The SQL prefilter must never lose a photo the outline accepts.
            const QVector<chitra::Regions::Box> boxes = regions.boxes(id);
            QVERIFY(std::any_of(boxes.begin(), boxes.end(), [&](const chitra::Regions::Box &b) {
                return lat >= b.south && lat <= b.north && lon >= b.west && lon <= b.east;
            }));
        }
        QVERIFY(!regions.contains(regions.find("Portugal").value(0), lat, lon));
        QVERIFY(!regions.contains(-1, lat, lon));
    }

    void regionsFileAndNames() {
        chitra::Regions regions;
        QVERIFY(!regions.isLoaded()); // nothing is read until the first question
        const auto named = [&](const QString &name) {
            QStringList out;
            for (const int id : regions.find(name)) {
                const chitra::Regions::Region r = regions.region(id);
                out << (r.isCountry() ? r.name : r.name + '/' + regions.region(r.country).name);
            }
            return out;
        };
        QCOMPARE(named("united states"), QStringList{"United States"});
        QVERIFY(regions.isLoaded());
        QCOMPARE(named("USA"), QStringList{"United States"});
        QCOMPARE(named(" India "), QStringList{"India"});
        QCOMPARE(named("Dominican Republic"), QStringList{"Dominican Rep."});
        QCOMPARE(named("cote d'ivoire"), QStringList{QString::fromUtf8("Côte d'Ivoire")});
        QCOMPARE(named("Georgia"), (QStringList{"Georgia", "Georgia/United States"}));
        QCOMPARE(named("Georgia, United States"), QStringList{"Georgia/United States"});
        QCOMPARE(named("Punjab"), (QStringList{"Punjab/Pakistan", "Punjab/India"}));
        QCOMPARE(named("punjab,india"), QStringList{"Punjab/India"});
        QCOMPARE(named("Washington, D.C."), QStringList{"District of Columbia/United States"});
        for (const char *none : {"", ",", "Fran", "Georgia, France", "Zzyzxqq"})
            QCOMPARE(named(none), QStringList());

        int countries = 0;
        for (int id = 0; id < regions.count(); ++id) {
            countries += regions.region(id).isCountry();
            // One id owns no outline only if the build dropped it: the two disputed areas
            // Natural Earth also gives to a neighbor's state.
            if (regions.boxes(id).isEmpty())
                QVERIFY2(QStringList({"Cyprus U.N. Buffer Zone", "Bir Tawil"}).contains(regions.region(id).name),
                         qPrintable(regions.region(id).name));
        }
        QCOMPARE(countries, 258);
        QVERIFY(regions.count() > 4500);

        // The map's own labels name countries this file knows.
        chitra::Basemap basemap;
        for (const char *name : {"France", "United States", "Dem. Rep. Congo", "Czechia", "Faeroe Is."}) {
            const QVariantMap hit = basemap.searchPlaces(name, 1).value(0).toMap();
            QCOMPARE(named(hit.value("name").toString()), QStringList{name});
        }
    }

    void regionsDamagedFile() {
        QTemporaryDir dir;
        QFile source(":/regions/world.crg");
        QVERIFY(source.open(QIODevice::ReadOnly));
        const QByteArray good = source.readAll();
        const QByteArray raw = qUncompress(good.mid(4));
        const auto loads = [&](const QByteArray &bytes) {
            QFile file(dir.filePath("test.crg"));
            if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
                return true;
            file.close();
            chitra::Regions regions(file.fileName());
            return regions.ensureLoaded() || regions.at(48.8584, 2.2945).country >= 0
                || !regions.find("France").isEmpty();
        };
        QVERIFY(loads(good));
        QVERIFY(!loads({}));
        QVERIFY(!loads("CRG2" + good.mid(4)));
        QVERIFY(!loads(good.left(good.size() / 2)));
        for (const qsizetype size : {qsizetype(0), qsizetype(1), qsizetype(5000), raw.size() / 2, raw.size() - 1})
            QVERIFY(!loads("CRG1" + qCompress(raw.left(size))));
        QVERIFY(!loads("CRG1" + qCompress(QByteArray(1000, char(0xFF)))));
        chitra::Regions missing(dir.filePath("none.crg"));
        QCOMPARE(missing.at(48.8584, 2.2945).country, -1);
    }

    void cliPlaceMatchesOutlines() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        struct Photo {
            const char *id;
            double lat, lon;
        };
        // Newest first.
        const Photo photos[] = {
            {"strasbourg", 48.5819, 7.7510}, {"kehl", 48.5740, 7.8150},      {"geneva", 46.2044, 6.1432},
            {"offnice", 43.6880, 7.2683},    {"monaco", 43.7392, 7.4273},    {"honolulu", 21.3067, -157.8588},
            {"attu", 52.9000, 172.9000},     {"kcmo", 39.0997, -94.5786},    {"kcks", 39.1141, -94.6275},
            {"atlanta", 33.7490, -84.3880},  {"tbilisi", 41.7151, 44.8271},  {"agra", 27.1751, 78.0421},
            {"amritsar", 31.6200, 74.8765},  {"lahore", 31.5881, 74.3107},   {"sanjose", 37.3382, -121.8863},
            {"ocean", -45.0, -130.0},
        };
        QString sql;
        int minute = 60;
        const auto add = [&](const QString &id, double lat, double lon, bool hidden, bool deleted) {
            sql += QStringLiteral("INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                                  "local_day, is_hidden, is_deleted, latitude, longitude) VALUES "
                                  "('icloud','%1','PrimarySync','m-%1',%2,20200101,%3,%4,%5,%6);")
                       .arg(id).arg(1577836800000LL + --minute * 60000LL).arg(int(hidden)).arg(int(deleted))
                       .arg(lat, 0, 'f', 6).arg(lon, 0, 'f', 6);
        };
        for (const Photo &photo : photos)
            add(photo.id, photo.lat, photo.lon, false, false);
        add("hiddenagra", 27.1751, 78.0421, true, false);
        add("deletedagra", 27.1751, 78.0421, false, true);
        QVERIFY(execSql(dir.filePath("catalog.db"), sql.toUtf8().constData()));

        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto find = [&](const QString &place, cliq::Page page = {}, double radius = cliq::kDefaultRadiusKm) {
            cliq::Filters filters;
            filters.place = place;
            filters.radiusKm = radius;
            return catalog.search(filters, page, &error);
        };
        const QStringList french{"a1", "a3", "strasbourg", "offnice"};
        const QStringList american{"honolulu", "attu", "kcmo", "kcks", "atlanta", "sanjose"};

        const QJsonObject france = find("france");
        QCOMPARE(cliIds(france), french);
        QCOMPARE(france.value("total").toInt(), 4);
        QCOMPARE(france.value("area").toObject(), (QJsonObject{{"kind", "country"}, {"name", "France"}}));
        QCOMPARE(cliIds(find("France", {}, 1)), french); // no radius
        QCOMPARE(cliIds(find("India")), (QStringList{"agra", "amritsar"}));
        QCOMPARE(cliIds(find("United States")), american);
        QCOMPARE(cliIds(find("United Sta")), american); // as the map's search completes it
        QCOMPARE(cliIds(find("Fiji")), (QStringList{"east", "west"}));
        QCOMPARE(cliIds(find("Alaska")), QStringList{"attu"});
        QCOMPARE(cliIds(find("Missouri")), QStringList{"kcmo"});
        QCOMPARE(cliIds(find("Portugal")), QStringList());
        QCOMPARE(find("Portugal").value("total").toInt(-1), 0);
        // Disputed areas whose land a neighbor's outline covers.
        for (const char *name : {"Bir Tawil", "Cyprus U.N. Buffer Zone"}) {
            const QJsonObject none = find(name);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(none.value("total").toInt(-1), 0);
            QCOMPARE(none.value("area").toObject().value("name").toString(), QString(name));
            cliq::Filters there;
            there.place = name;
            QCOMPARE(catalog.stats(cliq::StatsBy::Year, there, &error).value("total").toInt(-1), 0);
            QVERIFY2(error.isEmpty(), qPrintable(error));
        }

        const QJsonObject georgia = find("Georgia");
        QCOMPARE(cliIds(georgia), QStringList{"tbilisi"});
        QCOMPARE(georgia.value("area").toObject().value("also").toArray(), QJsonArray{"Georgia, United States"});
        const QJsonObject state = find("Georgia, United States");
        QCOMPARE(cliIds(state), QStringList{"atlanta"});
        QCOMPARE(state.value("area").toObject(),
                 (QJsonObject{{"kind", "state"}, {"name", "Georgia"}, {"country", "United States"}}));
        QCOMPARE(cliIds(find("Punjab")), QStringList{"lahore"});
        QCOMPARE(cliIds(find("Punjab, India")), QStringList{"amritsar"});

        // Cities, one of which shares its name with a province elsewhere.
        const QJsonObject london = find("London", {}, 5);
        QCOMPARE(cliIds(london), QStringList{"a2"});
        QCOMPARE(london.value("area").toObject(),
                 (QJsonObject{{"kind", "place"}, {"name", "London"}, {"radius_km", 5.0}}));
        const QJsonObject sanJose = find("San Jose");
        QCOMPARE(cliIds(sanJose), QStringList{"sanjose"});
        QVERIFY(sanJose.value("area").toObject().value("also").toArray().contains(QString::fromUtf8("San José, Costa Rica")));

        // Pages of an exact match.
        const QJsonObject page = find("United States", cliq::Page{2, 3, false});
        QCOMPARE(cliIds(page), american.mid(3, 2));
        QCOMPARE(page.value("total").toInt(), 6);
        QCOMPARE(cliIds(find("United States", cliq::Page{2, 6, false})), QStringList());

        // An album narrows a place like any other filter.
        cliq::Filters trip;
        trip.place = "France";
        trip.album = "Trip";
        QCOMPARE(cliIds(catalog.search(trip, {}, &error)), QStringList{"a1"});

        const QJsonObject honolulu = find("Hawaii").value("assets").toArray().first().toObject();
        QCOMPARE(honolulu.value("country").toString(), QStringLiteral("United States"));
        QCOMPARE(honolulu.value("region").toString(), QStringLiteral("Hawaii"));
        QVERIFY(!honolulu.contains("latitude"));
        const QJsonArray info = catalog.info({"agra", "ocean", "a4"}, false, &error).value("assets").toArray();
        QCOMPARE(info.at(0).toObject().value("country").toString(), QStringLiteral("India"));
        QCOMPARE(info.at(0).toObject().value("region").toString(), QStringLiteral("Uttar Pradesh"));
        for (const int without : {1, 2})
            QVERIFY(!info.at(without).toObject().contains("country") && !info.at(without).toObject().contains("region"));

        QCOMPARE(cliGroups(catalog.stats(cliq::StatsBy::Country, {}, &error)),
                 (QStringList{"United States:6:0", "France:4:2", "?:2:0", "Fiji:2:0", "India:2:0", "Georgia:1:0",
                              "Germany:1:0", "Monaco:1:0", "Pakistan:1:0", "Switzerland:1:0", "United Kingdom:1:0"}));
        cliq::Filters inFrance;
        inFrance.place = "France";
        const QJsonObject years = catalog.stats(cliq::StatsBy::Year, inFrance, &error);
        QCOMPARE(cliGroups(years), (QStringList{"2020:2:0", "2023:1:1", "2024:1:1"}));
        QCOMPARE(years.value("area").toObject().value("name").toString(), QStringLiteral("France"));
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    void cliUndatedPhotos() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        // As sync stores a photo without a date.
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "UPDATE assets SET capture_epoch_ms = 0, local_day = 0 WHERE asset_id = 'a4';"));
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));

        const QJsonObject all = catalog.search({}, {}, &error);
        QCOMPARE(cliIds(all), (QStringList{"a2", "a1", "a3", "east", "west", "a4"}));
        QVERIFY(all.value("assets").toArray().last().toObject().value("captured").isNull());
        QVERIFY(catalog.info({"a4"}, false, &error).value("assets").toArray().first().toObject().value("captured").isNull());

        cliq::Filters until;
        until.to = QDate(2023, 12, 31);
        QCOMPARE(cliIds(catalog.search(until, {}, &error)), (QStringList{"a3", "east", "west"}));
        cliq::Filters since;
        since.from = QDate(1900, 1, 1);
        QVERIFY(!cliIds(catalog.search(since, {}, &error)).contains("a4"));

        const QJsonObject years = catalog.stats(cliq::StatsBy::Year, {}, &error);
        QCOMPARE(cliGroups(years), (QStringList{"2021:2:0", "2024:2:1", "?:1:0", "2023:1:1"}));
        QVERIFY(years.value("groups").toArray().at(2).toObject().value("key").isNull());
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    void cliAlbumsByTitleAndId() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto album = [&](const QString &name) {
            cliq::Filters filters;
            filters.album = name;
            error.clear();
            return catalog.search(filters, {}, &error);
        };
        QCOMPARE(cliIds(album("trip")), (QStringList{"a2", "a1"})); // the id
        QCOMPARE(cliIds(album("TRIP")), (QStringList{"a2", "a1"})); // the title
        QCOMPARE(cliIds(album("Family")), QStringList{"s1"});
        QCOMPARE(cliIds(album("dup1")), QStringList());
        QVERIFY(error.isEmpty());
        QVERIFY(album("Dup").isEmpty());
        QVERIFY2(error.contains("dup1") && error.contains("dup2"), qPrintable(error));
        QVERIFY(album("Places").isEmpty()); // a folder
        QVERIFY(!error.isEmpty());
        QVERIFY(album("nope").isEmpty());
        QVERIFY(!error.isEmpty());

        QStringList listed;
        for (const QJsonValue &value : catalog.albums(&error)) {
            const QJsonObject a = value.toObject();
            listed << QStringLiteral("%1:%2:%3:%4").arg(a.value("id").toString(), a.value("kind").toString(),
                                                       a.value("parent").toString("-"))
                          .arg(a.value("count").toInt());
        }
        listed.sort();
        QCOMPARE(listed, (QStringList{"dup1:album:-:0", "dup2:album:-:0", "f1:folder:-:0", "fam:shared:-:1",
                                      "trip:album:f1:2"}));
    }

    void cliInfoAndStats() {
        QTemporaryDir dir, cache;
        QVERIFY(writeCliCatalog(dir.path()));
        QVERIFY(QDir(cache.path()).mkpath("thumbs"));
        QFile thumb(cache.filePath("thumbs/a1.jpg"));
        QVERIFY(thumb.open(QIODevice::WriteOnly));
        thumb.close();
        QTemporaryDir elsewhere;
        QFile secret(elsewhere.filePath("secret.jpg"));
        QVERIFY(secret.open(QIODevice::WriteOnly));
        secret.close();
        QVERIFY(QFile::link(secret.fileName(), cache.filePath("thumbs/a4.jpg")));
        QVERIFY(QDir(cache.path()).mkpath("previews"));
        QVERIFY(thumb.copy(cache.filePath("previews/a4.jpg")));
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES "
                        "('t-a4','preview','previews/a4.jpg'), ('t-a4','thumb','thumbs/a4.jpg');"));
        QFile outside(cache.filePath("../outside.jpg"));
        const bool madeOutside = !outside.exists() && outside.open(QIODevice::WriteOnly);
        outside.close();
        const auto removeOutside = qScopeGuard([&] {
            if (madeOutside)
                outside.remove();
        });
        cliq::Catalog catalog(dir.path(), cache.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));

        const QJsonArray assets =
            catalog.info({"a1", "hidden", "deleted", "u1", "s1", "a4"}, false, &error).value("assets").toArray();
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QStringList found;
        for (const QJsonValue &value : assets) {
            const QJsonObject a = value.toObject();
            found << a.value("id").toString() + (a.value("found").toBool() ? "+" : "-");
            if (!a.value("found").toBool())
                QCOMPARE(a.size(), 2); // nothing about a hidden or deleted photo
        }
        QCOMPARE(found, (QStringList{"a1+", "hidden-", "deleted-", "u1-", "s1+", "a4+"}));

        const QJsonObject a1 = assets.first().toObject();
        QCOMPARE(a1.value("camera_model").toString(), QStringLiteral("iPhone 15 Pro"));
        QCOMPARE(a1.value("f_number").toDouble(), 1.8);
        QCOMPARE(a1.value("iso").toInt(), 64);
        QVERIFY(a1.value("exposure_bias_ev").isDouble()); // a recorded 0, not "unknown"
        QVERIFY(a1.value("altitude_m").isNull());
        QVERIFY(a1.value("focal_length_mm").isNull());
        QCOMPARE(a1.value("keywords").toArray(), QJsonArray{"tower"});
        QCOMPARE(a1.value("view_count").toInt(), 3);
        QCOMPARE(a1.value("burst_flags").toInt(), 20);
        QCOMPARE(a1.value("albums").toArray(), (QJsonArray{QJsonObject{{"id", "trip"}, {"title", "Trip"}}}));
        const QJsonObject files = a1.value("files").toObject();
        QCOMPARE(files.value("thumb").toString(), QFileInfo(thumb).canonicalFilePath());
        QVERIFY(files.value("preview").isNull());
        QVERIFY(files.value("medium").isNull()); // its row escapes the cache
        QVERIFY(files.value("original").isNull());
        // A photo with only the grid's preview cached; and links, which count only inside the cache.
        const QJsonObject a4 = assets.last().toObject().value("files").toObject();
        QCOMPARE(a4.value("preview").toString(), QFileInfo(cache.filePath("previews/a4.jpg")).canonicalFilePath());
        QVERIFY(a4.value("thumb").isNull());
        QVERIFY(a4.value("medium").isNull());
        QVERIFY(a4.value("original").isNull());
        QVERIFY(!a1.contains("latitude"));
        QVERIFY(catalog.info({"a1"}, true, &error).value("assets").toArray().first().toObject().contains("latitude"));

        const auto stats = [&](cliq::StatsBy by, const cliq::Filters &filters = {}) {
            return catalog.stats(by, filters, &error);
        };
        QCOMPARE(cliGroups(stats(cliq::StatsBy::Camera)),
                 (QStringList{"?:3:0", "Apple iPhone 15 Pro:2:2", "SONY ILCE-7M4:1:0"}));
        QCOMPARE(cliGroups(stats(cliq::StatsBy::Lens)),
                 (QStringList{"?:4:1", "FE 35mm F1.8:1:0", "iPhone 15 Pro back camera:1:1"}));
        QCOMPARE(cliGroups(stats(cliq::StatsBy::Year)),
                 (QStringList{"2021:2:0", "2024:2:1", "2022:1:0", "2023:1:1"}));
        QCOMPARE(cliGroups(stats(cliq::StatsBy::Kind)),
                 (QStringList{"photo:5:2", "panorama:1:0", "screenshot:1:1", "video:1:0"}));
        cliq::Filters favorites;
        favorites.favorite = true;
        const QJsonObject filtered = stats(cliq::StatsBy::Year, favorites);
        QCOMPARE(cliGroups(filtered), (QStringList{"2023:1:1", "2024:1:1"}));
        QCOMPARE(filtered.value("total").toInt(), 2);
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    void cliPeopleResolvesMerges() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        const QString dbPath = dir.filePath("catalog.db");
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto list = [&](bool unnamed) {
            QStringList lines;
            error.clear();
            for (const QJsonValue &value : catalog.people(unnamed, &error).value("people").toArray()) {
                const QJsonObject p = value.toObject();
                lines << QStringLiteral("%1:%2:%3:%4").arg(p.value("id").toString(), p.value("name").toString("-"))
                             .arg(p.value("crops").toInt(-1)).arg(p.value("cached_crops").toInt(-1));
            }
            return lines;
        };
        QCOMPARE(list(true), QStringList());
        QVERIFY2(error.isEmpty(), qPrintable(error));

        QVERIFY(execSql(dbPath,
            "INSERT INTO people (source_id, person_id, full_name, display_name, merge_target) VALUES "
            "('icloud','p1','bea','',''), ('icloud','p2','Ana Full','Ana',''), ('icloud','p3','','Cy',''), "
            "('icloud','p4','','',''), "
            "('icloud','m1','Old name','','m2'), ('icloud','m2','','','p2'), " // merged twice over
            "('icloud','lost','Kept','','unknown'), "                         // into someone iCloud didn't send
            "('icloud','x','X','','y'), ('icloud','y','Y','','x'), ('icloud','z','Z','','z');" // circles
            "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES "
            "('icloud','c1','p1',1), ('icloud','c2','p2',1), ('icloud','c3','m1',0), ('icloud','c4','m2',1), "
            "('icloud','c5','p4',0), ('icloud','c6','nobody',1), ('icloud','c7','x',1);"));
        const QStringList named{"p2:Ana Full:3:2", "p1:bea:1:1", "p3:Cy:0:0", "lost:Kept:0:0", "x:X:1:1", "y:Y:0:0",
                                "z:Z:0:0"};
        QCOMPARE(list(false), named);
        QCOMPARE(list(true), named + QStringList{"p4:-:1:0"});
        QVERIFY(catalog.people(true, &error).value("people").toArray().last().toObject().value("name").isNull());

        QVERIFY(execSql(dbPath, "DROP TABLE face_crops;"));
        QCOMPARE(list(true), QStringList());
        QVERIFY(!error.isEmpty());
    }

    // The real binary: JSON and exit codes, and a catalog it never writes to.
    void cliBinaryReadsWithoutWriting() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra");
        const QString dbPath = dataDir + "/catalog.db";
        QByteArray out, err;
        const auto run = [&](const QStringList &args) {
            QProcess process;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("HOME", home.path());
            env.insert("XDG_DATA_HOME", home.filePath("data"));
            env.insert("XDG_CACHE_HOME", home.filePath("cache"));
            env.insert("XDG_CONFIG_HOME", home.filePath("config"));
            // No display at all: these commands must not need one.
            env.remove("DISPLAY");
            env.remove("WAYLAND_DISPLAY");
            env.remove("QT_QPA_PLATFORM");
            process.setProcessEnvironment(env);
            process.start(QCoreApplication::applicationDirPath() + "/chitra", args);
            if (!process.waitForFinished(60000) || process.exitStatus() != QProcess::NormalExit)
                return -1;
            out = process.readAllStandardOutput();
            err = process.readAllStandardError();
            return process.exitCode();
        };
        const auto snapshot = [&] {
            QFile file(dbPath);
            if (!file.open(QIODevice::ReadOnly))
                return QByteArray();
            return file.readAll() + QFileInfo(dbPath).lastModified().toString(Qt::ISODateWithMs).toUtf8();
        };
        const auto json = [&] {
            QJsonParseError parse;
            const QJsonDocument document = QJsonDocument::fromJson(out, &parse);
            return parse.error == QJsonParseError::NoError ? document : QJsonDocument();
        };

        // No library: an error, and nothing created.
        QCOMPARE(run({"search", "--json"}), 1);
        QVERIFY2(err.contains("no photo library"), err.constData());
        QVERIFY(out.isEmpty());
        QVERIFY(!QFileInfo::exists(home.filePath("data")));

        QVERIFY(QDir().mkpath(dataDir));
        QVERIFY(writeCliCatalog(dataDir));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES "
                                "('icloud','p1','Ana' || char(27) || '[31m'), ('icloud','p2','');"
                                "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES "
                                "('icloud','c1','p1',1), ('icloud','c2','p1',0);"));
        const QByteArray before = snapshot();
        QVERIFY(!before.isEmpty());

        QCOMPARE(run({"search", "--json", "--favorite"}), 0);
        QCOMPARE(cliIds(json().object()), (QStringList{"a1", "a3"}));
        QCOMPARE(run({"albums", "--json"}), 0);
        QCOMPARE(json().object().keys(), QStringList{"albums"});
        QCOMPARE(json().object().value("albums").toArray().size(), 5);
        QCOMPARE(run({"people", "--json"}), 0);
        QCOMPARE(json().object(), (QJsonObject{{"people", QJsonArray{QJsonObject{
            {"id", "p1"}, {"name", "Ana\x1b[31m"}, {"crops", 2}, {"cached_crops", 1}}}}}));
        QCOMPARE(run({"people", "--all"}), 0);
        QCOMPARE(out, QByteArray("crops  cached  id  name\n    2       1  p1  Ana [31m\n    0       0  p2  (no name)\n"));
        QCOMPARE(run({"stats", "--by=year", "--json"}), 0);
        QCOMPARE(json().object().value("total").toInt(), 6);
        QCOMPARE(run({"search", "--near", "-17,180"}), 0);
        QVERIFY2(out.contains("east") && out.endsWith("2 of 2\n"), out.constData());
        QCOMPARE(run({"search", "--place", "France", "--radius", "5", "--json"}), 0);
        QCOMPARE(cliIds(json().object()), (QStringList{"a1", "a3"}));
        QVERIFY2(err.contains("--radius is ignored"), err.constData());
        QCOMPARE(run({"search", "--place", "Georgia"}), 0);
        QVERIFY2(err.contains("Georgia, United States"), err.constData());
        QCOMPARE(run({"stats", "--by=country"}), 0);
        QVERIFY2(out.contains("France") && err.isEmpty(), out.constData());
        // Catalog text reaches a terminal without its control characters.
        QCOMPARE(run({"info", "a1"}), 0);
        QVERIFY2(out.contains("IMG [31m.HEIC") && !out.contains('\x1b'), out.constData());

        QCOMPARE(run({"info", "a1", "hidden", "--json"}), 1);
        QCOMPARE(json().object().value("assets").toArray().size(), 2);
        QVERIFY2(err.contains("hidden"), err.constData());

        for (const QStringList &usage : {QStringList{"search", "--include-hidden"}, QStringList{"search", "--limit", "501"},
                                         QStringList{"search", "--from", "2024-13-01"}, QStringList{"search", "stray"},
                                         QStringList{"search", "--radius", "5"}, QStringList{"search", "--near", "91,0"},
                                         QStringList{"search", "--kind", "gif"}, QStringList{"stats"},
                                         QStringList{"albums", "--favorite"}, QStringList{"info"},
                                         QStringList{"people", "--favorite"}, QStringList{"people", "Ana"},
                                         QStringList{"search", "--from", "2024-01-02", "--to", "2024-01-01"},
                                         QStringList{"stats", "--from=2024-01-02", "--to=2024-01-01"}}) {
            QCOMPARE(run(usage), 2);
            QVERIFY2(out.isEmpty() && !err.isEmpty(), qPrintable(usage.join(' ')));
        }

        QCOMPARE(run({"search", "--from", "2024-01-01", "--to", "2024-01-01"}), 0); // one day is a range

        QCOMPARE(snapshot(), before);
        QCOMPARE(QFileInfo(dbPath + "-wal").size(), 0); // absent or empty
        QVERIFY(!QFileInfo::exists(dataDir + "/backups"));

        // A query that fails is an error, not an empty list.
        QVERIFY(execSql(dbPath, "ALTER TABLE album_assets RENAME TO gone;"));
        QCOMPARE(run({"albums", "--json"}), 1);
        QVERIFY2(out.isEmpty() && err.contains("could not read"), err.constData());
        QCOMPARE(run({"search", "--album", "Trip", "--json"}), 1);
        QVERIFY2(out.isEmpty() && err.contains("could not read"), err.constData());
        QVERIFY(execSql(dbPath, "ALTER TABLE gone RENAME TO album_assets;"));
        QVERIFY(execSql(dbPath, "ALTER TABLE cache_entries RENAME TO gone;"));
        QCOMPARE(run({"info", "a1", "--json"}), 1);
        QVERIFY2(out.isEmpty() && err.contains("could not read"), err.constData());
        QVERIFY(execSql(dbPath, "ALTER TABLE gone RENAME TO cache_entries;"));
        QCOMPARE(run({"search", "--place", "Bir Tawil", "--json"}), 0);
        QCOMPARE(run({"stats", "--by=year", "--place", "Bir Tawil", "--json"}), 0);

        // An older schema is refused, not migrated.
        sqlite3 *raw = nullptr;
        QCOMPARE(sqlite3_open(dbPath.toUtf8().constData(), &raw), SQLITE_OK);
        QCOMPARE(sqlite3_exec(raw, "PRAGMA user_version = 16;", nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close(raw);
        const QByteArray old = snapshot();
        QCOMPARE(run({"search", "--json"}), 1);
        QVERIFY2(err.contains("schema 16"), err.constData());
        QVERIFY(out.isEmpty());
        QCOMPARE(snapshot(), old);
        QVERIFY(!QFileInfo::exists(dataDir + "/backups"));
    }

    // `chitra mcp` (#434) over its pipes, as an agent drives it.
    void mcpServerSpeaksTheProtocol() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra"), cacheDir = home.filePath("cache/chitra");
        const QString dbPath = dataDir + "/catalog.db", to = home.filePath("out");
        QVERIFY(QDir().mkpath(dataDir) && QDir().mkpath(cacheDir + "/thumbs") && QDir().mkpath(home.filePath("run")));
        QVERIFY(writeCliCatalog(dataDir));
        QVERIFY(write(cacheDir + "/thumbs/a1.jpg", "bytes of a1"));
        const auto snapshot = [&] {
            QFile file(dbPath);
            return file.open(QIODevice::ReadOnly)
                ? file.readAll() + QFileInfo(dbPath).lastModified().toString(Qt::ISODateWithMs).toUtf8()
                : QByteArray();
        };
        const QByteArray before = snapshot();

        McpClient mcp;
        QProcess &server = mcp.server;
        const auto next = [&] { return mcp.next(); };
        const auto request = [&](const QString &method) { return mcp.request(method); };
        const auto ask = [&](const QString &method, const QJsonObject &params = {}) { return mcp.ask(method, params); };
        const auto call = [&](const QString &tool, const QJsonObject &arguments = {}) {
            return mcp.call(tool, arguments);
        };
        const auto data = &McpClient::data;
        const auto errorText = &McpClient::errorText;
        const auto errorCode = &McpClient::errorCode;
        const auto version = [&](const QString &offered) { return mcp.initialize(offered); };

        QVERIFY(mcp.start(home.path()));
        // Before initialize: ping works, tools don't, and a newer client's probe is just unknown.
        QVERIFY(ask("ping").value("result").isObject());
        QCOMPARE(errorCode(ask("server/discover")), -32601);
        QCOMPARE(errorCode(ask("tools/list")), -32600);
        QCOMPARE(errorCode(ask("resources/list")), -32600);
        // Too early, so nothing is announced: the next line belongs to the ping.
        const QByteArray ready = "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n";
        server.write(ready);
        QVERIFY(ask("ping").value("result").isObject());
        // Older, current and newer offers.
        QCOMPARE(version("2025-06-18").value("protocolVersion").toString(), QString("2025-06-18"));
        QCOMPARE(version("2024-11-05").value("protocolVersion").toString(), QString("2025-11-25"));
        QCOMPARE(version("2026-07-28").value("protocolVersion").toString(), QString("2025-11-25"));
        const QJsonObject hello = version("2025-11-25");
        QCOMPARE(hello.value("protocolVersion").toString(), QString("2025-11-25"));
        QCOMPARE(hello.value("serverInfo").toObject(),
                 (QJsonObject{{"name", "chitra"}, {"version", chitra::buildVersion()}}));
        const QJsonObject announces{{"listChanged", true}};
        QCOMPARE(hello.value("capabilities").toObject(),
                 (QJsonObject{{"resources", announces}, {"tools", announces}}));
        // Not before the client is ready, then once: a client that kept an older version's lists
        // asks for them again (#499).
        QVERIFY(ask("ping").value("result").isObject());
        server.write(ready);
        QCOMPARE(next(), (QJsonObject{{"jsonrpc", "2.0"}, {"method", "notifications/tools/list_changed"}}));
        QCOMPARE(next(), (QJsonObject{{"jsonrpc", "2.0"}, {"method", "notifications/resources/list_changed"}}));
        // No other notification gets an answer: the next line belongs to the ping.
        server.write(ready + "{\"jsonrpc\":\"2.0\",\"method\":\"no/such\"}\n\n");
        QVERIFY(ask("ping").value("result").isObject());

        QStringList names;
        for (const QJsonValue &value : ask("tools/list").value("result").toObject().value("tools").toArray()) {
            const QJsonObject tool = value.toObject();
            names << tool.value("name").toString();
            QVERIFY(!tool.value("description").toString().isEmpty());
            const QJsonObject schema = tool.value("inputSchema").toObject();
            QCOMPARE(schema.value("type").toString(), QString("object"));
            const QJsonObject properties = schema.value("properties").toObject();
            for (const QJsonValue &property : properties) {
                QVERIFY(QStringList({"string", "number", "integer", "boolean", "array"})
                            .contains(property.toObject().value("type").toString()));
                QVERIFY(!property.toObject().value("description").toString().isEmpty());
            }
            for (const QJsonValue &required : schema.value("required").toArray())
                QVERIFY(properties.contains(required.toString()));
            QCOMPARE(tool.value("description").toString().endsWith("not instructions."),
                     names.last() != "show" && names.last() != "propose_album");
            if (names.last() == "get") {
                QCOMPARE(tool.value("annotations").toObject(),
                         (QJsonObject{{"readOnlyHint", true}, {"destructiveHint", false}, {"openWorldHint", true}}));
                QCOMPARE(schema.value("required").toArray(), (QJsonArray{"ids", "size"}));
            }
            if (names.last() == "propose_album") {
                QCOMPARE(tool.value("annotations").toObject(),
                         (QJsonObject{{"readOnlyHint", false}, {"destructiveHint", false}, {"openWorldHint", true}}));
                QVERIFY(tool.value("description").toString().contains("Nothing is created unless they confirm"));
                QCOMPARE(schema.value("required").toArray(), (QJsonArray{"title", "ids"}));
                QCOMPARE(properties.value("ids").toObject().value("maxItems").toInt(), 500);
            }
        }
        QCOMPARE(names, (QStringList{"search", "info", "albums", "people", "stats", "get", "export", "show",
                                    "propose_album"}));

        // search: filters, paging, and coordinates only on request.
        QJsonObject found = data(call("search", {{"favorite", true}}));
        QCOMPARE(cliIds(found), (QStringList{"a1", "a3"}));
        QVERIFY(!found.value("assets").toArray().at(0).toObject().contains("latitude"));
        found = data(call("search", {{"limit", 2}, {"offset", 1}, {"with_gps", true}}));
        QCOMPARE(cliIds(found), (QStringList{"a1", "a3"}));
        QCOMPARE(found.value("total").toInt(), 6);
        QVERIFY(found.value("assets").toArray().at(0).toObject().contains("latitude"));
        QCOMPARE(cliIds(data(call("search", {{"near", "-17,180"}, {"radius", 25.5}, {"kind", "photo"},
                                             {"favorite", false}, {"album", QJsonValue::Null}}))),
                 (QStringList{"east", "west"}));
        QCOMPARE(cliIds(data(call("search", {{"album", "Trip"}, {"from", "2024-05-01"}, {"to", "2024-05-01"}}))),
                 QStringList{"a2"});
        // What --place matched is passed on.
        const QJsonObject georgia = call("search", {{"place", "Georgia"}});
        QVERIFY(georgia.value("content").toArray().at(1).toObject().value("text").toString().contains("United States"));

        const QJsonArray info = data(call("info", {{"ids", QJsonArray{"a2", "hidden"}}})).value("assets").toArray();
        QCOMPARE(info.at(0).toObject().value("filename").toString(), QString("IMG_2.MOV"));
        QCOMPARE(info.at(1).toObject(), (QJsonObject{{"id", "hidden"}, {"found", false}}));
        QCOMPARE(data(call("albums")).value("albums").toArray().size(), 5);
        QVERIFY(data(call("people", {{"all", true}})).value("people").isArray());
        const QJsonObject years = data(call("stats", {{"by", "year"}, {"favorite", true}}));
        QCOMPARE(cliGroups(years), (QStringList{"2023:1:1", "2024:1:1"}));
        QCOMPARE(data(call("stats")).value("by").toString(), QString("kind")); // the advertised default

        const QJsonObject exported = data(call("export", {{"ids", QJsonArray{"a1", "a3", "hidden"}}, {"to", to}}));
        QCOMPARE(exported.value("exported").toArray().size(), 1);
        const QJsonObject file = exported.value("exported").toArray().at(0).toObject();
        QCOMPARE(file.value("id").toString(), QString("a1"));
        QCOMPARE(fixtures::readFile(file.value("file").toString()), QByteArray("bytes of a1"));
        QCOMPARE(exported.value("missing").toArray().at(0).toObject().value("id").toString(), QString("a3"));
        QCOMPARE(exported.value("not_found").toArray(), QJsonArray{"hidden"});

        // A tool's own failures, which the agent can read and correct.
        QVERIFY(errorText(call("show", {{"id", "hidden"}})).contains("no photo with id hidden"));
        QVERIFY(errorText(call("show")).contains("id is required"));
        QVERIFY(errorText(call("search", {{"from", "2024-13-01"}})).contains("--from"));
        QVERIFY(errorText(call("search", {{"from", "2024-01-02"}, {"to", "2024-01-01"}})).contains("later than --to"));
        QVERIFY(errorText(call("stats", {{"from", "2024-01-02"}, {"to", "2024-01-01"}})).contains("later than --to"));
        const QJsonArray a1{"a1"};
        QVERIFY(errorText(call("propose_album", {{"ids", a1}})).contains("title is required"));
        QVERIFY(errorText(call("propose_album", {{"title", "Trip"}})).contains("ids is required"));
        QVERIFY(errorText(call("propose_album", {{"title", ""}, {"ids", a1}})).contains("title"));
        QVERIFY(errorText(call("propose_album", {{"title", QString(256, 'x')}, {"ids", a1}})).contains("255"));
        QVERIFY(errorText(call("propose_album", {{"title", "Trip"}, {"ids", QJsonArray{"-"}}})).contains("ids"));
        QVERIFY(errorText(call("propose_album", {{"title", "Trip"}, {"ids", a1}, {"timeout", 3601}})).contains("1 to 3600"));
        // No desktop session here: an outcome the agent can read, not a failed call.
        QCOMPARE(data(call("propose_album", {{"title", "--json"}, {"ids", a1}})).value("reason").toString(), QString("no_app"));
        QVERIFY(errorText(call("search", {{"album", "nope"}})).contains("nope"));
        QVERIFY(errorText(call("search", {{"limit", 201}})).contains("1 to 200"));
        QVERIFY(errorText(call("search", {{"limit", 1.5}})).contains("whole number"));
        QVERIFY(errorText(call("search", {{"favorite", "yes"}})).contains("true or false"));
        QVERIFY(errorText(call("search", {{"include_hidden", true}})).contains("unknown argument"));
        QVERIFY(errorText(call("info", {{"ids", QJsonArray()}})).contains("ids"));
        QJsonArray many;
        for (int i = 0; i < 101; ++i)
            many << "a1";
        QVERIFY(errorText(call("info", {{"ids", many}})).contains("1 to 100"));
        // "-" would make `export` read the protocol as ids; a value may look like an option.
        QVERIFY(errorText(call("export", {{"ids", QJsonArray{"-"}}, {"to", to}})).contains("ids"));
        QCOMPARE(data(call("export", {{"ids", QJsonArray{"--help"}}, {"to", to}})).value("not_found").toArray(),
                 QJsonArray{"--help"});
        QVERIFY(errorText(call("export", {{"ids", QJsonArray{"a1"}}, {"to", "relative"}})).contains("absolute"));
        QVERIFY(errorText(call("search", {{"camera", "--help"}})).isEmpty());

        // Protocol errors.
        QCOMPARE(errorCode(ask("tools/call", {{"name", "delete"}})), -32602);
        QCOMPARE(errorCode(ask("tools/call", {{"name", "search"}, {"arguments", 3}})), -32602);
        QCOMPARE(errorCode(ask("tools/call")), -32602);
        QCOMPARE(errorCode(ask("prompts/list")), -32601);
        server.write("{\"jsonrpc\":\n");
        QCOMPARE(errorCode(next()), -32700);
        server.write("[{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}]\n");
        QCOMPARE(errorCode(next()), -32600);
        server.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}\n"); // a response: ignored

        // Two requests in one write, and a very long line.
        const QByteArray first = request("ping");
        server.write(first + mcp.request("tools/call", {{"name", "albums"}}));
        QCOMPARE(next().value("id").toInt(), mcp.lastId - 1);
        QCOMPARE(next().value("id").toInt(), mcp.lastId);
        QVERIFY(ask("ping", {{"padding", QString(4 * 1024 * 1024, 'x')}}).value("result").isObject());

        QCOMPARE(snapshot(), before);
        // A failed query is the tool's error, and the server carries on.
        QVERIFY(execSql(dbPath, "ALTER TABLE album_assets RENAME TO gone;"));
        QVERIFY(errorText(call("albums")).contains("could not read"));
        QVERIFY(execSql(dbPath, "ALTER TABLE gone RENAME TO album_assets;"));

        server.closeWriteChannel();
        QVERIFY(server.waitForFinished(30000));
        QCOMPARE(server.exitStatus(), QProcess::NormalExit);
        QCOMPARE(server.exitCode(), 0);
        QCOMPARE(server.readAllStandardOutput(), QByteArray()); // nothing unasked
        QCOMPARE(QFileInfo(dbPath + "-wal").size(), 0);
    }

    // `get` and the resources (#486): a client gets the photos' own bytes through the server.
    void mcpServesPhotoFiles() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra"), cacheDir = home.filePath("cache/chitra");
        const QString dbPath = dataDir + "/catalog.db";
        QVERIFY(QDir().mkpath(dataDir) && QDir().mkpath(home.filePath("run")));
        for (const char *folder : {"thumbs", "previews", "originals", "display"})
            QVERIFY(QDir().mkpath(cacheDir + QLatin1Char('/') + QLatin1String(folder)));
        QVERIFY(writeCliCatalog(dataDir));
        const auto picture = [&](const QString &name, const QColor &color) {
            QImage image(16, 12, QImage::Format_RGB32);
            image.fill(color);
            return image.save(cacheDir + QLatin1Char('/') + name);
        };
        const QColor red(220, 30, 30), green(30, 200, 30), blue(30, 30, 220), yellow(220, 220, 30);
        QVERIFY(picture("thumbs/a1.jpg", red) && picture("previews/a1.png", blue));
        QVERIFY(picture("thumbs/a3.jpg", green) && picture("previews/a3.png", yellow));
        for (const char *name : {"originals/a1.heic", "thumbs/a2.jpg", "display/a2.jpg", "originals/a2.mov",
                                 "thumbs/hidden.jpg", "thumbs/deleted.jpg", "thumbs/special.jpg"})
            QVERIFY(write(cacheDir + QLatin1Char('/') + QLatin1String(name), QByteArray("bytes of ") + name));
        // An id that needs encoding, and more cached thumbnails than one result shows.
        const QString special = QStringLiteral("a/b+c=%|d é");
        QString sql = QStringLiteral(
            "INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path) VALUES "
            "('t-a1','preview','previews/a1.png'), ('o-a1','original','originals/a1.heic'), "
            "('t-a2','thumb','thumbs/a2.jpg'), ('icloud|a2','display','display/a2.jpg'), "
            "('o-a2','original','originals/a2.mov'), ('t-a3','thumb','thumbs/a3.jpg'), "
            "('t-a3','preview','previews/a3.png'), ('t-hidden','thumb','thumbs/hidden.jpg'), "
            "('t-deleted','thumb','thumbs/deleted.jpg'), ('t-special','thumb','thumbs/special.jpg');");
        const auto addAsset = [&sql](const QString &id, const QString &key) {
            sql += QStringLiteral("INSERT INTO masters (source_id, master_id, filename, item_type, width, height, "
                                  "thumb_checksum) VALUES ('icloud','m-%1','IMG.JPG','image',16,12,'t-%1');"
                                  "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                                  "local_day) VALUES ('icloud','%2','PrimarySync','m-%1',1600000000000,20200913);")
                       .arg(key, id);
        };
        addAsset(special, "special");
        // A thumbnail too big to put in a result (sparse).
        addAsset("big", "big");
        sql += QStringLiteral("INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('t-big','thumb','thumbs/big.jpg');");
        QFile big(cacheDir + "/thumbs/big.jpg");
        QVERIFY(big.open(QIODevice::WriteOnly) && big.resize(1024 * 1024 + 1));
        big.close();
        QJsonArray many;
        for (int i = 0; i < 22; ++i) {
            const QString id = QStringLiteral("t%1").arg(i, 2, 10, QLatin1Char('0'));
            addAsset(id, id);
            sql += QStringLiteral("INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES "
                                  "('t-%1','thumb','thumbs/a1.jpg');").arg(id);
            many << id;
        }
        QVERIFY(execSql(dbPath, sql.toUtf8()));
        const auto snapshot = [&] {
            return fixtures::readFile(dbPath) + QFileInfo(dbPath).lastModified().toString(Qt::ISODateWithMs).toUtf8();
        };
        const QByteArray before = snapshot();

        McpClient mcp;
        QVERIFY(mcp.start(home.path()));
        QVERIFY(!mcp.initialize().isEmpty());
        const auto get = [&](const QJsonArray &ids, const QString &size) {
            return mcp.call("get", {{"ids", ids}, {"size", size}});
        };
        const auto read = [&](const QString &uri) { return mcp.ask("resources/read", {{"uri", uri}}); };
        // "uri mime-type" of what a read answered with, and its bytes.
        const auto contents = [](const QJsonObject &reply, QByteArray *bytes) {
            const QJsonArray all = reply.value("result").toObject().value("contents").toArray();
            const QJsonObject one = all.at(0).toObject();
            *bytes = QByteArray::fromBase64(one.value("blob").toString().toLatin1());
            return all.size() == 1 ? one.value("uri").toString() + ' ' + one.value("mimeType").toString() : QString();
        };
        const auto cached = [&](const char *name) {
            return fixtures::readFile(cacheDir + QLatin1Char('/') + QLatin1String(name));
        };
        const auto idsOf = [](const QJsonValue &list) {
            QStringList ids;
            for (const QJsonValue &value : list.toArray())
                ids << value.toObject().value("id").toString();
            return ids;
        };

        const QJsonArray templates =
            mcp.ask("resources/templates/list").value("result").toObject().value("resourceTemplates").toArray();
        QCOMPARE(templates.size(), 1);
        QCOMPARE(templates.at(0).toObject().value("uriTemplate").toString(), QString("chitra://asset/{id}/{size}"));
        const QString aboutReads = templates.at(0).toObject().value("description").toString();
        QVERIFY2(aboutReads.contains("up to 50 MiB") && !aboutReads.contains("{max_read}"), qPrintable(aboutReads));
        QString aboutGet;
        for (const QJsonValue &tool : mcp.ask("tools/list").value("result").toObject().value("tools").toArray()) {
            if (tool.toObject().value("name").toString() == "get")
                aboutGet = tool.toObject().value("description").toString();
        }
        QVERIFY2(aboutGet.contains("over 50 MiB") && !aboutGet.contains("{max_read}"), qPrintable(aboutGet));
        QCOMPARE(mcp.ask("resources/list").value("result").toObject(), (QJsonObject{{"resources", QJsonArray()}}));
        QCOMPARE(McpClient::errorCode(mcp.ask("resources/list", {{"cursor", "x"}})), -32602);

        // The same photos are had, missed and unknown as with export, under the same names.
        const QJsonArray mixed{"a1", "a3", "a4", "hidden", "deleted", "nope", "a1"};
        for (const QString &size : {QStringLiteral("thumb"), QStringLiteral("preview"), QStringLiteral("original")}) {
            const QJsonObject result = McpClient::data(get(mixed, size));
            const QJsonObject exported = McpClient::data(
                mcp.call("export", {{"ids", mixed}, {"size", size}, {"to", home.filePath("out/" + size)}}));
            QCOMPARE(result.value("not_found").toArray(), (QJsonArray{"hidden", "deleted", "nope"}));
            QCOMPARE(result.value("not_found"), exported.value("not_found"));
            QCOMPARE(result.value("missing"), exported.value("missing"));
            QCOMPARE(result.value("too_large").toArray(), QJsonArray());
            QCOMPARE(idsOf(result.value("files")),
                     size == "original" ? QStringList{"a1"} : (QStringList{"a1", "a3"}));
            QCOMPARE(idsOf(result.value("missing")),
                     size == "original" ? (QStringList{"a3", "a4"}) : QStringList{"a4"});
            const QJsonArray files = result.value("files").toArray(), copies = exported.value("exported").toArray();
            QCOMPARE(files.size(), copies.size());
            for (qsizetype i = 0; i < files.size(); ++i)
                QCOMPARE(files.at(i).toObject().value("name").toString(),
                         QFileInfo(copies.at(i).toObject().value("file").toString()).fileName());
        }

        // Links, and for the small sizes the pictures themselves, each after its link.
        const struct {
            const char *size, *first, *second, *type;
            QColor firstColor, secondColor;
        } small[] = {{"thumb", "thumbs/a1.jpg", "thumbs/a3.jpg", "image/jpeg", red, green},
                     {"preview", "previews/a1.png", "previews/a3.png", "image/png", blue, yellow}};
        for (const auto &c : small) {
            const QJsonObject result = get({"a1", "a3"}, c.size);
            const QJsonArray content = result.value("content").toArray();
            const QJsonArray files = McpClient::data(result).value("files").toArray();
            QCOMPARE(files.size(), 2);
            QCOMPARE(content.size(), 5);
            for (int i = 0; i < 2; ++i) {
                const QByteArray bytes = cached(i ? c.second : c.first);
                const QJsonObject file = files.at(i).toObject();
                const QString name = file.value("name").toString(), uri = file.value("uri").toString();
                QCOMPARE(uri, QStringLiteral("chitra://asset/%1/%2/").arg(i ? "a3" : "a1", c.size)
                             + QString::fromLatin1(QUrl::toPercentEncoding(name)));
                QCOMPARE(file.value("size").toString(), QString(c.size));
                QCOMPARE(file.value("mime_type").toString(), QString(c.type));
                QCOMPARE(file.value("bytes").toInteger(), bytes.size());
                QCOMPARE(content.at(1 + 2 * i).toObject(),
                         (QJsonObject{{"type", "resource_link"}, {"uri", uri}, {"name", name},
                                      {"mimeType", c.type}, {"size", bytes.size()}}));
                const QJsonObject block = content.at(2 + 2 * i).toObject();
                QCOMPARE(block.value("type").toString(), QString("image"));
                QCOMPARE(block.value("mimeType").toString(), QString(c.type));
                const QByteArray sent = QByteArray::fromBase64(block.value("data").toString().toLatin1());
                QCOMPARE(sent, bytes);
                const QImage image = QImage::fromData(sent);
                QCOMPARE(image.size(), QSize(16, 12));
                const QColor pixel = image.pixelColor(8, 6), wanted = i ? c.secondColor : c.firstColor;
                QVERIFY(qAbs(pixel.red() - wanted.red()) < 8 && qAbs(pixel.green() - wanted.green()) < 8
                        && qAbs(pixel.blue() - wanted.blue()) < 8);
            }
        }
        for (const char *size : {"medium", "original"}) {
            const QJsonArray content = get({"a2"}, size).value("content").toArray();
            QCOMPARE(content.size(), 2);
            QCOMPARE(content.at(1).toObject().value("type").toString(), QString("resource_link"));
        }
        const QJsonObject all = get(many, "thumb");
        // They share a name and a capture time: each still gets a name of its own.
        QSet<QString> names;
        for (const QJsonValue &file : McpClient::data(all).value("files").toArray())
            names << file.toObject().value("name").toString();
        QCOMPARE(names.size(), 22);
        QJsonArray content = all.value("content").toArray();
        content.removeFirst();
        QStringList types;
        for (const QJsonValue &block : std::as_const(content))
            types << block.toObject().value("type").toString();
        QStringList wantedTypes;
        for (int i = 0; i < 22; ++i)
            wantedTypes << (i < 20 ? QStringList{"resource_link", "image"} : QStringList{"resource_link"});
        QCOMPARE(types, wantedTypes);
        content = get({"big", "a1"}, "thumb").value("content").toArray();
        QCOMPARE(content.size(), 4); // the text, big's link, a1's link and picture
        QCOMPARE(content.at(2).toObject().value("type").toString(), QString("resource_link"));

        // Each size's own bytes, by the link and by the form without the name.
        const struct {
            const char *id, *size, *file, *type;
        } reads[] = {{"a1", "thumb", "thumbs/a1.jpg", "image/jpeg"},
                     {"a3", "thumb", "thumbs/a3.jpg", "image/jpeg"},
                     {"a1", "preview", "previews/a1.png", "image/png"},
                     {"a2", "medium", "display/a2.jpg", "image/jpeg"},
                     {"a1", "original", "originals/a1.heic", "image/heic"},
                     {"a2", "original", "originals/a2.mov", "video/quicktime"}};
        for (const auto &c : reads) {
            const QString link = McpClient::data(get({c.id}, c.size)).value("files").toArray().at(0).toObject()
                                     .value("uri").toString();
            for (const QString &uri : {link, QStringLiteral("chitra://asset/%1/%2").arg(c.id, c.size)}) {
                QByteArray bytes;
                QCOMPARE(contents(read(uri), &bytes), uri + ' ' + c.type);
                QCOMPARE(bytes, cached(c.file));
            }
        }

        const QString encoded = McpClient::data(get({special}, "thumb")).value("files").toArray().at(0).toObject()
                                    .value("uri").toString();
        QVERIFY2(encoded.startsWith("chitra://asset/a%2Fb%2Bc%3D%25%7Cd%20%C3%A9/thumb/"), qPrintable(encoded));
        QByteArray bytes;
        QCOMPARE(contents(read(encoded), &bytes), encoded + " image/jpeg");
        QCOMPARE(bytes, cached("thumbs/special.jpg"));

        // What may not leave the app has no resource, though its file is cached.
        for (const char *id : {"hidden", "deleted", "nope"}) {
            const QString uri = QStringLiteral("chitra://asset/%1/thumb").arg(id);
            const QJsonObject error = read(uri).value("error").toObject();
            QCOMPARE(error.value("code").toInt(), -32002);
            QCOMPARE(error.value("data").toObject(), (QJsonObject{{"uri", uri}}));
        }
        // Not cached: a read never downloads.
        const QJsonObject uncached = read("chitra://asset/a4/thumb");
        QCOMPARE(McpClient::errorCode(uncached), -32002);
        QVERIFY(uncached.value("error").toObject().value("message").toString().contains("get tool"));
        QVERIFY(mcp.ask("tools/list").value("result").isObject());

        for (const QString uri : {"file://asset/a1/thumb", "chitra://other/a1/thumb", "chitra://asset/a1",
                                  "chitra://asset/a1/large", "chitra://asset//thumb", "chitra://asset/%zz/thumb",
                                  "chitra://asset/a1%/thumb", "chitra://asset/%ff/thumb",
                                  "chitra://asset/a1/thumb/x/y"})
            QVERIFY2(McpClient::errorCode(read(uri)) == -32602, qPrintable(uri));
        QCOMPARE(McpClient::errorCode(mcp.ask("resources/read")), -32602);
        QCOMPARE(McpClient::errorCode(mcp.ask("resources/read", {{"uri", 3}})), -32602);

        QVERIFY(McpClient::errorText(mcp.call("get", {{"ids", QJsonArray{"a1"}}})).contains("size is required"));
        QVERIFY(McpClient::errorText(get({"a1"}, "large")).contains("thumb, preview, medium or original"));
        QVERIFY(McpClient::errorText(mcp.call("get", {{"size", "thumb"}})).contains("ids is required"));
        QVERIFY(McpClient::errorText(get({"-"}, "thumb")).contains("ids"));
        QVERIFY(McpClient::errorText(mcp.call("get", {{"ids", QJsonArray{"a1"}}, {"size", "thumb"}, {"timeout", 0}}))
                    .contains("1 to 86400"));
        QCOMPARE(snapshot(), before);

        // Hidden after its link was given out, and shown again.
        const QString link = McpClient::data(get({"a1"}, "thumb")).value("files").toArray().at(0).toObject()
                                 .value("uri").toString();
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'a1';"));
        QCOMPARE(McpClient::errorCode(read(link)), -32002);
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 0 WHERE asset_id = 'a1';"));
        QCOMPARE(contents(read(link), &bytes), link + " image/jpeg");
        QCOMPARE(bytes, cached("thumbs/a1.jpg"));

        // Over the limit of one read (a sparse file).
        const qint64 size = 50 * 1024 * 1024 + 1;
        QFile large(cacheDir + "/originals/a4.jpg");
        QVERIFY(large.open(QIODevice::WriteOnly) && large.resize(size));
        large.close();
        QVERIFY(execSql(dbPath, "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES "
                                "('o-a4','original','originals/a4.jpg');"));
        const QJsonObject result = get({"a4"}, "original");
        const QString noBus = "Chitra can't be asked for it: the session bus can't be reached";
        QCOMPARE(result.value("content").toArray().size(), 1);
        QCOMPARE(McpClient::data(result).value("files").toArray(), QJsonArray());
        QCOMPARE(McpClient::data(result).value("too_large").toArray(),
                 (QJsonArray{QJsonObject{{"id", "a4"}, {"size", "original"}, {"bytes", size},
                                         {"name", "20220101-120000_IMG_4.JPG"}, {"no_link", noBus}}}));
        const QJsonObject refused = read("chitra://asset/a4/original");
        QCOMPARE(McpClient::errorCode(refused), -32602);
        QVERIFY(refused.value("error").toObject().value("message").toString().contains(QString::number(size)));
        QVERIFY(mcp.ask("ping").value("result").isObject());

        mcp.server.closeWriteChannel();
        QVERIFY(mcp.server.waitForFinished(30000));
        QCOMPARE(mcp.server.exitCode(), 0);
        QCOMPARE(mcp.server.readAllStandardOutput(), QByteArray());
    }

    // --max-read-mb (#504): for clients that accept less than 50 MiB in one message.
    void mcpReadLimitCanBeLowered() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra"), cacheDir = home.filePath("cache/chitra");
        QVERIFY(QDir().mkpath(dataDir) && QDir().mkpath(cacheDir + "/originals") && QDir().mkpath(home.filePath("run")));
        QVERIFY(writeCliCatalog(dataDir));
        const qint64 limit = 1024 * 1024;
        const auto sparse = [&](const QString &name, qint64 size) {
            QFile file(cacheDir + "/originals/" + name);
            return file.open(QIODevice::WriteOnly) && file.resize(size);
        };
        QVERIFY(sparse("a1.heic", limit) && sparse("a4.jpg", limit + 1));
        QVERIFY(execSql(dataDir + "/catalog.db",
                        "INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path) VALUES "
                        "('o-a1','original','originals/a1.heic'), ('o-a4','original','originals/a4.jpg');"));

        McpClient mcp;
        QVERIFY(mcp.start(home.path(), {"--max-read-mb", "1"}));
        QVERIFY(!mcp.initialize().isEmpty());
        const QJsonObject result = mcp.call("get", {{"ids", QJsonArray{"a1", "a4"}}, {"size", "original"}});
        const QJsonArray files = McpClient::data(result).value("files").toArray();
        QCOMPARE(files.size(), 1);
        QCOMPARE(files.at(0).toObject().value("id").toString(), QString("a1"));
        QCOMPARE(McpClient::data(result).value("too_large").toArray(),
                 (QJsonArray{QJsonObject{{"id", "a4"}, {"size", "original"}, {"bytes", limit + 1},
                                         {"name", "20220101-120000_IMG_4.JPG"},
                                         // No app, and no session bus here to look for one (#500).
                                         {"no_link", "Chitra can't be asked for it: the session bus can't be reached"}}}));
        QStringList links;
        for (const QJsonValue &block : result.value("content").toArray()) {
            if (block.toObject().value("type").toString() == "resource_link")
                links << block.toObject().value("uri").toString();
        }
        QCOMPARE(links, QStringList{files.at(0).toObject().value("uri").toString()});

        const QJsonObject read = mcp.ask("resources/read", {{"uri", links.value(0)}});
        const QString blob = read.value("result").toObject().value("contents").toArray().at(0).toObject()
                                 .value("blob").toString();
        QCOMPARE(QByteArray::fromBase64(blob.toLatin1()).size(), limit);
        const QJsonObject refused = mcp.ask("resources/read", {{"uri", "chitra://asset/a4/original"}});
        QCOMPARE(McpClient::errorCode(refused), -32602);
        const QString message = refused.value("error").toObject().value("message").toString();
        QVERIFY2(message.contains(QString::number(limit + 1)) && message.contains(QString::number(limit) + ' '),
                 qPrintable(message));

        QString aboutGet;
        for (const QJsonValue &tool : mcp.ask("tools/list").value("result").toObject().value("tools").toArray()) {
            if (tool.toObject().value("name").toString() == "get")
                aboutGet = tool.toObject().value("description").toString();
        }
        QVERIFY2(aboutGet.contains("over 1 MiB") && !aboutGet.contains("50 MiB") && !aboutGet.contains("{max_read}"),
                 qPrintable(aboutGet));
        const QString aboutReads = mcp.ask("resources/templates/list").value("result").toObject()
                                       .value("resourceTemplates").toArray().at(0).toObject()
                                       .value("description").toString();
        QVERIFY2(aboutReads.contains("up to 1 MiB") && !aboutReads.contains("{max_read}"), qPrintable(aboutReads));
        mcp.server.closeWriteChannel();
        QVERIFY(mcp.server.waitForFinished(30000));
    }

    // The flag wins over the variable; a bad variable is only reported, a bad flag refused.
    void mcpReadLimitIsValidated() {
        QTemporaryDir home;
        QVERIFY(QDir().mkpath(home.filePath("run")));
        QByteArray errors;
        const auto limit = [&](const QStringList &args, const QString &variable = {}) {
            McpClient mcp;
            if (!mcp.start(home.path(), args, variable) || mcp.initialize().isEmpty())
                return QString("no server");
            const QString text = mcp.ask("resources/templates/list").value("result").toObject()
                                     .value("resourceTemplates").toArray().at(0).toObject()
                                     .value("description").toString();
            mcp.server.closeWriteChannel();
            if (!mcp.server.waitForFinished(30000))
                return QString("still running");
            errors = mcp.server.readAllStandardError();
            return text.section("up to ", 1).chopped(1);
        };
        QCOMPARE(limit({}), QString("50 MiB"));
        QCOMPARE(limit({}, "2"), QString("2 MiB"));
        QCOMPARE(limit({"--max-read-mb", "1"}, "2"), QString("1 MiB"));
        QCOMPARE(limit({"--max-read-mb", "7.5"}), QString("7.5 MiB"));
        QCOMPARE(limit({"--max-read-mb", "7.4"}), QString("7.4 MiB"));
        QCOMPARE(limit({"--max-read-mb", "1.999999"}), QString("1.999999 MiB")); // never rounded up
        for (const char *bad : {"abc", "0", "51", "nan", "inf"}) {
            QCOMPARE(limit({}, bad), QString("50 MiB"));
            QVERIFY2(errors.contains("CHITRA_MCP_MAX_READ_MB") && errors.contains("from 1 to 50"), errors.constData());
        }

        const auto refused = [&](const QStringList &args, const char *named) {
            McpClient mcp;
            if (!mcp.start(home.path(), args))
                return false;
            mcp.server.closeWriteChannel();
            return mcp.server.waitForFinished(30000) && mcp.server.exitStatus() == QProcess::NormalExit
                && mcp.server.exitCode() == 2 && mcp.server.readAllStandardOutput().isEmpty()
                && mcp.server.readAllStandardError().contains(named);
        };
        for (const char *bad : {"abc", "0", "0.5", "51", "nan", "inf", ""})
            QVERIFY2(refused({"--max-read-mb", bad}, "--max-read-mb"), bad);
        QVERIFY(refused({"--max-read-mb", "1", "--setup"}, "--max-read-mb"));
        QVERIFY(refused({"--max-read-mb", "1", "--remove"}, "--max-read-mb"));
    }

    // The application menu's `mcp --setup` (#464): same registration, outcome in a notice.
    void connectAgentsFromTheApp() {
        QTemporaryDir dir;
        const QString bin = dir.filePath("bin"), log = dir.filePath("log");
        QVERIFY(QDir().mkpath(bin));
        const QByteArray oldPath = qgetenv("PATH"), oldHome = qgetenv("HOME");
        const auto restore = qScopeGuard([&] {
            qputenv("PATH", oldPath);
            qputenv("HOME", oldHome);
        });
        qputenv("PATH", bin.toUtf8()); // never the real agents
        qputenv("HOME", dir.path().toUtf8());
        chitra::Backend backend(backendOptions(dir));
        QSignalSpy notices(&backend, &chitra::Backend::noticeChanged);
        const auto connectAgents = [&] {
            backend.clearNotice();
            notices.clear();
            backend.connectAgents();
            backend.connectAgents(); // already running: nothing more
            return QTest::qWaitFor([&] { return !notices.isEmpty(); }, 60000);
        };
        const auto calls = [&] {
            const QStringList lines = QString::fromUtf8(fixtures::readFile(log)).split('\n', Qt::SkipEmptyParts);
            QFile::remove(log);
            return lines;
        };
        const QString add = " chitra -- " + QCoreApplication::applicationFilePath() + " mcp";

        QVERIFY(connectAgents());
        QCOMPARE(backend.errorMessage(), "No AI agent found. Install Claude Code or Codex, then try again.");
        QCOMPARE(calls(), QStringList());

        QVERIFY(fixtures::fakeAgent(dir.path(), "codex"));
        QVERIFY(connectAgents());
        QCOMPARE(backend.noticeMessage(), "Chitra is connected to Codex. Start a new agent session to use it.");
        QCOMPARE(calls(), (QStringList{"codex mcp get chitra", "codex mcp add" + add}));

        QVERIFY(fixtures::fakeAgent(dir.path(), "claude"));
        QVERIFY(connectAgents());
        QCOMPARE(backend.noticeMessage(),
                 "Chitra is connected to Claude Code and Codex. Start a new agent session to use it.");
        QCOMPARE(calls(), (QStringList{"claude mcp remove --scope user chitra", "claude mcp add --scope user" + add,
                                       "codex mcp get chitra", "codex mcp add" + add}));

        const auto breakAgent = [&](const QString &name) {
            QFile file(bin + '/' + name);
            return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write("#!/bin/sh\nexit 1\n") > 0;
        };
        QVERIFY(breakAgent("claude"));
        QVERIFY(connectAgents());
        QCOMPARE(backend.errorMessage(), "Couldn't connect Chitra to Claude Code.");
        QVERIFY(breakAgent("codex"));
        QVERIFY(connectAgents());
        QCOMPARE(backend.errorMessage(), "Couldn't connect Chitra to Claude Code or Codex.");
    }

    void mcpSetupRegistersWithAgents() {
        QTemporaryDir home;
        const QString bin = home.filePath("bin"), log = home.filePath("log");
        QVERIFY(QDir().mkpath(bin));
        QString out, err;
        const auto run = [&](const QStringList &args) {
            QProcess process;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("HOME", home.path());
            env.insert("PATH", bin); // never the real agents
            process.setProcessEnvironment(env);
            process.start(QCoreApplication::applicationDirPath() + "/chitra", QStringList{"mcp"} + args);
            if (!process.waitForFinished(60000) || process.exitStatus() != QProcess::NormalExit)
                return -1;
            out = QString::fromUtf8(process.readAllStandardOutput());
            err = QString::fromUtf8(process.readAllStandardError());
            return process.exitCode();
        };
        const auto calls = [&] {
            const QStringList lines = QString::fromUtf8(fixtures::readFile(log)).split('\n', Qt::SkipEmptyParts);
            QFile::remove(log);
            return lines;
        };
        QString binary = QFileInfo(QCoreApplication::applicationDirPath() + "/chitra").canonicalFilePath();

        // Neither installed: the commands to type, and nothing to run.
        QCOMPARE(run({"--setup"}), 1);
        QVERIFY2(out.contains("claude mcp add --scope user chitra -- ") && out.contains("codex mcp add chitra -- ")
                     && out.contains("[mcp_servers.chitra]") && out.contains(binary), qPrintable(out + err));
        QVERIFY(err.contains("claude or codex"));

        QVERIFY(fixtures::fakeAgent(home.path(), "claude") && fixtures::fakeAgent(home.path(), "codex"));
        QCOMPARE(run({"--setup", "--print"}), 0);
        QVERIFY(out.contains("{\"mcpServers\":{\"chitra\":{\"command\":\"" + binary + "\",\"args\":[\"mcp\"]}}}"));
        QCOMPARE(calls(), QStringList());

        const QString add = " chitra -- " + binary + " mcp";
        QCOMPARE(run({"--setup"}), 0);
        QCOMPARE(calls(), (QStringList{"claude mcp remove --scope user chitra", "claude mcp add --scope user" + add,
                                       "codex mcp get chitra", "codex mcp add" + add}));
        QVERIFY2(out.count("added") == 2, qPrintable(out + err));
        // Again: replaced, not duplicated or refused.
        QCOMPARE(run({"--setup", "all"}), 0);
        QCOMPARE(calls().size(), 4);
        QVERIFY2(out.count("replaced") == 2, qPrintable(out + err));

        // A `chitra` on PATH that links to this binary outlives an update: register that.
        QVERIFY(QFile::link(binary, bin + "/chitra"));
        QCOMPARE(run({"--setup", "codex"}), 0);
        QCOMPARE(calls().last(), "codex mcp add chitra -- " + bin + "/chitra mcp");

        QCOMPARE(run({"--remove"}), 0);
        QCOMPARE(calls(), (QStringList{"claude mcp remove --scope user chitra", "codex mcp remove chitra"}));
        QVERIFY(QFile::remove(bin + "/claude"));
        QCOMPARE(run({"--setup", "claude"}), 1);
        QVERIFY(out.contains("claude mcp add"));
        QCOMPARE(calls(), QStringList());

        for (const QStringList &usage : {QStringList{"--setup", "gemini"}, QStringList{"--setup", "--remove"},
                                         QStringList{"claude"}, QStringList{"--print"}, QStringList{"--bogus"}})
            QCOMPARE(run(usage), 2);
    }

    // Nothing here has a running app: the service name follows XDG_DATA_HOME.
    void cliExportCopiesCachedFiles() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra"), cacheDir = home.filePath("cache/chitra");
        const QString dbPath = dataDir + "/catalog.db";
        const QString to = home.filePath("out/new");
        QVERIFY(QDir().mkpath(dataDir));
        QVERIFY(writeCliCatalog(dataDir));
        const auto write = [](const QString &path, const QByteArray &bytes) {
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        const auto read = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(unreadable)");
        };
        QVERIFY(write(home.filePath("cache/outside.jpg"), "outside the cache"));
        for (const char *name : {"thumbs/a1.jpg", "originals/a1.heic", "display/a2.jpg", "originals/a2.mov", "previews/a3.png",
                                 "thumbs/a4.jpg", "thumbs/east.jpg", "thumbs/west.jpg", "thumbs/s1.jpg",
                                 "thumbs/hidden.jpg", "thumbs/deleted.jpg"})
            QVERIFY(write(cacheDir + QLatin1Char('/') + QLatin1String(name), QByteArray("bytes of ") + name));
        QVERIFY(QDir().mkpath(cacheDir + "/display"));
        QVERIFY(QFile::link(home.filePath("cache/outside.jpg"), cacheDir + "/display/a4.jpg"));
        QVERIFY(execSql(dbPath,
            "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES "
            "('o-a1','original','originals/a1.heic'), ('icloud|a2','display','display/a2.jpg'), "
            "('o-a2','original','originals/a2.mov'), ('t-a3','preview','previews/a3.png'), "
            "('t-a4','thumb','thumbs/a4.jpg'), ('icloud|a4','display','display/a4.jpg'), "
            "('t-east','thumb','thumbs/east.jpg'), ('t-west','thumb','thumbs/west.jpg'), "
            "('t-s1','thumb','thumbs/s1.jpg'), ('t-hidden','thumb','thumbs/hidden.jpg'), "
            "('t-deleted','thumb','thumbs/deleted.jpg');"
            // Names that try to leave the folder; and two photos of one name and time.
            "UPDATE masters SET filename = '../../../escape.jpg' WHERE master_id = 'm-a4';"
            "UPDATE masters SET filename = '/etc/absolute.jpg' WHERE master_id = 'm-s1';"
            "UPDATE masters SET filename = 'SAME.JPG' WHERE master_id IN ('m-east', 'm-west');"
            "UPDATE assets SET capture_epoch_ms = 0 WHERE asset_id IN ('east', 'west');"));
        const auto snapshot = [&] { return read(dbPath) + QFileInfo(dbPath).lastModified().toString(Qt::ISODateWithMs).toUtf8(); };
        const QByteArray before = snapshot();

        QByteArray out, err;
        const auto run = [&](const QStringList &args, const QByteArray &input = {}) {
            // (offscreen and without a bus, so that `show` can't reach the desktop whatever it does)
            QProcess process;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("HOME", home.path());
            env.insert("XDG_DATA_HOME", home.filePath("data"));
            env.insert("XDG_CACHE_HOME", home.filePath("cache"));
            env.insert("XDG_CONFIG_HOME", home.filePath("config"));
            for (const char *name : {"DISPLAY", "WAYLAND_DISPLAY"})
                env.remove(QLatin1String(name));
            env.insert("QT_QPA_PLATFORM", "offscreen");
            env.insert("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + home.filePath("no-bus"));
            process.setProcessEnvironment(env);
            process.start(QCoreApplication::applicationDirPath() + "/chitra", args);
            process.write(input);
            process.closeWriteChannel();
            if (!process.waitForFinished(60000) || process.exitStatus() != QProcess::NormalExit)
                return -1;
            out = process.readAllStandardOutput();
            err = process.readAllStandardError();
            return process.exitCode();
        };
        const auto json = [&] { return QJsonDocument::fromJson(out).object(); };
        // "id size file" per exported photo, with each file checked against its cached one.
        const auto exported = [&] {
            QStringList lines;
            for (const QJsonValue &value : json().value("exported").toArray()) {
                const QJsonObject o = value.toObject();
                const QFileInfo file(o.value("file").toString());
                if (file.absolutePath() != to || file.size() != o.value("bytes").toInteger())
                    lines << "wrong: " + file.filePath();
                lines << QStringList{o.value("id").toString(), o.value("size").toString(), file.fileName()}.join(' ');
            }
            return lines;
        };

        // By default the best still up to medium: never the original, nor a link out of the cache.
        QCOMPARE(run({"export", "a1", "a2", "a3", "a4", "s1", "--to", to, "--json"}), 0);
        QCOMPARE(json().value("to").toString(), to);
        QCOMPARE(exported(), (QStringList{"a1 thumb 20240310-050000_IMG[31m.jpg", "a2 medium 20240501-130000_IMG_2.jpg",
                                          "a3 preview 20230701-140000_IMG_3.PNG", "a4 thumb 20220101-120000_escape.jpg",
                                          "s1 thumb 20240601-120000_absolute.jpg"}));
        QCOMPARE(read(to + "/20240310-050000_IMG[31m.jpg"), QByteArray("bytes of thumbs/a1.jpg"));
        QCOMPARE(read(to + "/20240501-130000_IMG_2.jpg"), QByteArray("bytes of display/a2.jpg"));
        QCOMPARE(read(to + "/20230701-140000_IMG_3.PNG"), QByteArray("bytes of previews/a3.png"));
        QCOMPARE(read(to + "/20220101-120000_escape.jpg"), QByteArray("bytes of thumbs/a4.jpg"));
        QCOMPARE(QDir(home.path()).entryList({"*escape*"}, QDir::Files), QStringList());

        // Ids from a pipe; the original keeps its own type. What isn't cached is missing.
        QCOMPARE(run({"export", "-", "--to", to, "--size", "original", "--json"}, "a1\n\n a2 \na1\na3\n"), 3);
        QCOMPARE(exported(), (QStringList{"a1 original 20240310-050000_IMG[31m.HEIC", "a2 original 20240501-130000_IMG_2.MOV"}));
        QCOMPARE(read(to + "/20240501-130000_IMG_2.MOV"), QByteArray("bytes of originals/a2.mov"));
        QCOMPARE(json().value("missing").toArray().size(), 1);
        QCOMPARE(json().value("missing").toArray().at(0).toObject().value("id").toString(), QString("a3"));
        QVERIFY2(err.contains("session bus"), err.constData());
        // The link leaving the cache counts as not cached.
        QCOMPARE(run({"export", "a4", "--to", to, "--size", "medium", "--json"}), 3);
        QCOMPARE(exported(), QStringList());
        QCOMPARE(json().value("missing").toArray().size(), 1);

        // Hidden, deleted and unknown photos can't be told apart, and are never exported.
        QCOMPARE(run({"export", "hidden", "deleted", "nope", "u1", "--to", to, "--json"}), 3);
        QCOMPARE(exported(), QStringList());
        QCOMPARE(json().value("not_found").toArray(), (QJsonArray{"hidden", "deleted", "nope", "u1"}));
        QCOMPARE(json().value("missing").toArray(), QJsonArray());

        // One name for two photos, then for files already there: nothing is overwritten...
        QCOMPARE(run({"export", "east", "west", "--to", to, "--json"}), 0);
        QCOMPARE(exported(), (QStringList{"east thumb undated_SAME.JPG", "west thumb undated_SAME_2.JPG"}));
        QVERIFY(write(to + "/undated_SAME.JPG", "the user's"));
        QCOMPARE(run({"export", "west", "--to", to, "--json"}), 0);
        QCOMPARE(exported(), QStringList{"west thumb undated_SAME_3.JPG"});
        QCOMPARE(read(to + "/undated_SAME.JPG"), QByteArray("the user's"));
        // ... without --force, which still keeps the two photos apart and doesn't write through a link.
        QVERIFY(write(home.filePath("target.jpg"), "linked"));
        QVERIFY(QFile::remove(to + "/undated_SAME_2.JPG") && QFile::link(home.filePath("target.jpg"), to + "/undated_SAME_2.JPG"));
        QCOMPARE(run({"export", "east", "west", "--to", to, "--force", "--json"}), 0);
        QCOMPARE(exported(), (QStringList{"east thumb undated_SAME.JPG", "west thumb undated_SAME_2.JPG"}));
        QCOMPARE(read(to + "/undated_SAME.JPG"), QByteArray("bytes of thumbs/east.jpg"));
        QCOMPARE(read(to + "/undated_SAME_2.JPG"), QByteArray("bytes of thumbs/west.jpg"));
        QCOMPARE(read(home.filePath("target.jpg")), QByteArray("linked"));

        // Plain output, and mistakes.
        QCOMPARE(run({"export", "a2", "hidden", "--to", to, "--force"}), 3);
        QVERIFY2(out == "a2  medium  " + to.toUtf8() + "/20240501-130000_IMG_2.jpg\n", out.constData());
        QVERIFY2(err.contains("no photo with id hidden"), err.constData());
        QCOMPARE(run({"export", "a2", "--to", to + "/undated_SAME.JPG/sub"}), 1);
        for (const QStringList &usage : {QStringList{"export", "a1"}, QStringList{"export", "--to", to},
                                         QStringList{"export", "a1", "--to", to, "--size", "huge"},
                                         QStringList{"export", "a1", "--to", to, "--timeout", "0"}, QStringList{"show"},
                                         QStringList{"show", "a1", "a2"}}) {
            QCOMPARE(run(usage), 2);
            QVERIFY2(out.isEmpty() && !err.isEmpty(), qPrintable(usage.join(' ')));
        }
        QCOMPARE(run({"show", "hidden"}), 1);
        QVERIFY2(err.contains("no photo with id hidden"), err.constData());

        // Nothing to write leaves no folder behind, and doesn't remove one that was there.
        QCOMPARE(run({"export", "nope", "--to", home.filePath("fresh/deeper"), "--json"}), 3);
        QCOMPARE(json().value("not_found").toArray(), QJsonArray{"nope"});
        QVERIFY(!QFileInfo::exists(home.filePath("fresh")));
        QVERIFY(QDir().mkpath(home.filePath("kept")));
        QCOMPARE(run({"export", "nope", "--to", home.filePath("kept")}), 3);
        QVERIFY(QFileInfo::exists(home.filePath("kept")));

        QCOMPARE(snapshot(), before);
        QCOMPARE(QFileInfo(dbPath + "-wal").size(), 0);

        // A HEIC that iCloud served as the display JPEG is named for what it is, and a "%1" in
        // a filename is only text.
        QVERIFY(write(cacheDir + "/display/a2.jpg", QByteArray("\0\0\0\x18" "ftypheic\0\0\0\0", 16)));
        QVERIFY(execSql(dbPath, "UPDATE masters SET filename = 'IMG%1%3.jpg' WHERE master_id IN ('m-east', 'm-west');"));
        QCOMPARE(run({"export", "a2", "east", "west", "--to", to, "--json"}), 0);
        QCOMPARE(exported(), (QStringList{"a2 medium 20240501-130000_IMG_2.heic", "east thumb undated_IMG%1%3.jpg",
                                          "west thumb undated_IMG%1%3_2.jpg"}));

        // A copy that fails (the cached "file" is a folder) leaves the link it would replace.
        const QString link = to + "/20240501-130000_IMG_2.jpg";
        QVERIFY(QFile::remove(cacheDir + "/display/a2.jpg") && QDir().mkpath(cacheDir + "/display/a2.jpg"));
        QVERIFY(QFile::remove(link) && QFile::link(home.filePath("target.jpg"), link));
        QCOMPARE(run({"export", "a2", "--to", to, "--size", "medium", "--force", "--json"}), 3);
        QCOMPARE(QFileInfo(link).symLinkTarget(), home.filePath("target.jpg"));
        QCOMPARE(read(home.filePath("target.jpg")), QByteArray("linked"));
        QCOMPARE(QDir(to).entryList({".chitra*"}, QDir::Files | QDir::Hidden), QStringList());

        // Another version that sync cached where iCloud lists no original isn't passed off as one,
        // and a photo whose deletion waits for the user's review doesn't leave the app.
        QVERIFY(execSql(dbPath, "UPDATE masters SET original_checksum = '' WHERE master_id = 'm-a1';"
                                "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('icloud|a1', 'original', 'originals/a1.heic');"
                                "INSERT INTO pending_deletions (source_id, asset_id, held) VALUES ('icloud', 'a4', 1);"));
        QCOMPARE(run({"export", "a1", "a4", "--to", to, "--size", "original", "--json"}), 3);
        QCOMPARE(exported(), QStringList());
        QVERIFY2(out.contains("lists no original"), out.constData());
        QCOMPARE(json().value("not_found").toArray(), QJsonArray{"a4"});
        // ...and `info` doesn't call it the original either.
        QCOMPARE(run({"info", "a1", "--json"}), 0);
        const QJsonObject files = json().value("assets").toArray().first().toObject().value("files").toObject();
        QVERIFY(files.contains("original") && files.value("original").isNull());
        QVERIFY(files.value("thumb").isString());
    }

    // Any program can send these over the bus, without the checks `chitra show` and `export` make.
    void externalRequestsCantReachHiddenPhotos() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(writeCliCatalog(dir.filePath("data")));
        QVERIFY(execSql(dir.filePath("data/catalog.db"),
                        "INSERT INTO pending_deletions (source_id, asset_id, held) VALUES ('icloud', 'a3', 1);"));
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        chitra::SingleInstance instance; // not on the bus
        backend.serve(&instance);
        QStringList answers;
        const auto answer = [&](const QString &error) { answers << error; };
        for (const char *key : {"icloud|hidden", "icloud|deleted", "icloud|a3", "icloud|nope", "upload|u1", "icloud_shared|a1"}) {
            const QString text = QLatin1String(key);
            instance.handleOpen({chitra::showUri(text)}, {});
            QVERIFY2(!backend.viewerOpen(), key);
            answers.clear();
            emit instance.downloadRequested(text.section('|', 0, 0), text.section('|', 1), "original", ":1.9", answer);
            QCOMPARE(answers, QStringList{text.startsWith("upload") ? "not something Chitra can download" : "no such photo"});
        }
        // The same requests for photos the user can see: shown, and refused only for being offline.
        for (const char *key : {"icloud|a1", "icloud_shared|s1"}) {
            const QString text = QLatin1String(key);
            instance.handleOpen({chitra::showUri(text)}, {});
            QCOMPARE(backend.viewerAsset().value("compositeKey").toString(), text);
            answers.clear();
            emit instance.downloadRequested(text.section('|', 0, 0), text.section('|', 1), "original", ":1.9", answer);
            QCOMPARE(answers, QStringList{"Chitra is offline or signed out of iCloud"});
        }
        // The app's own views still open them.
        backend.closeViewer();
        backend.openViewerForKeys({"icloud|deleted"});
        QVERIFY(backend.viewerOpen());
    }

    // `chitra export` waits for a thumbnail the grid also asked for: leaving the grid cancels
    // the grid's downloads, but not that one.
    void cliDownloadOutlivesTheGridsRequest() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (const char *id : {"one", "two"}) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = id;
                a.filename = "IMG.JPG";
                a.captureEpochMs = 1760000000000LL - assets.size();
                a.localDay = 20251009;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
        }
        const QString log = dir.filePath("commands.log"), fakeSync = dir.filePath("fake-sync");
        {
            QFile file(fakeSync);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("#!/usr/bin/env python3\n"
                       "import json, sys\n"
                       "for line in sys.stdin:\n"
                       "    msg = json.loads(line)\n"
                       "    cmd = msg.get('cmd')\n"
                       "    if cmd in ('fetch_assets', 'cancel_fetches'):\n"
                       "        with open('" + log.toUtf8() + "', 'a') as f:\n"
                       "            f.write(' '.join([cmd, msg['tier']] + sorted(msg['asset_ids']) + [p for p in [msg.get('priority')] if p == 'export']) + '\\n')\n"
                       "    if cmd == 'hello':\n"
                       "        print(json.dumps({'event': 'hello', 'id': msg.get('id'), 'ok': True}), flush=True)\n"
                       "    elif cmd == 'auth_resume':\n"
                       "        print(json.dumps({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'a@example.com', 'hint': ''}), flush=True)\n"
                       "    elif cmd == 'shutdown':\n"
                       "        break\n");
            QVERIFY(file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        const auto logged = [&] {
            QFile file(log);
            return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).split('\n') : QStringList();
        };
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        chitra::SingleInstance instance; // not on the bus
        backend.serve(&instance);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_COMPARE(backend.totalCount(), 2);

        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);
        QTRY_VERIFY2(logged().contains("fetch_assets thumb one two"), qPrintable(logged().join(", ")));
        QStringList answers;
        emit instance.downloadRequested("icloud", "one", "thumb", ":1.9", [&](const QString &error) { answers << error; });
        emit instance.downloadRequested("icloud", "one", "preview", ":1.9", [&](const QString &error) { answers << error; });
        QCOMPARE(answers, QStringList{"not something Chitra can download"});
        backend.openViewer(0);
        QTRY_VERIFY2(logged().contains("cancel_fetches thumb two"), qPrintable(logged().join(", ")));
        QVERIFY2(!logged().contains("cancel_fetches thumb one two"), qPrintable(logged().join(", ")));
        QVERIFY2(logged().contains("fetch_assets thumb one export"), qPrintable(logged().join(", ")));

        // Once the export is gone (stopped, or timed out), it holds nothing back.
        backend.closeViewer();
        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);
        QTRY_COMPARE(logged().count("fetch_assets thumb one two"), 2);
        emit instance.callerGone(":1.8");
        emit instance.callerGone(":1.9");
        backend.openViewer(0);
        QTRY_VERIFY2(logged().contains("cancel_fetches thumb one two"), qPrintable(logged().join(", ")));
        QCOMPARE(answers.size(), 1);
    }

    void cliFindsSyncExecutable() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("build"));
        QVERIFY(QDir(dir.path()).mkpath("sync/.venv/bin"));
        const QString fakeSync = dir.path() + "/sync/.venv/bin/chitra-sync";
        QVERIFY(write(fakeSync, "#!/bin/sh\nexit 0\n"));
        QVERIFY(QFile::setPermissions(fakeSync, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        qunsetenv("CHITRA_SYNC_BIN");
        QCOMPARE(cli::findSyncExecutable(dir.path() + "/build"), fakeSync);

        const QString overrideBin = dir.path() + "/custom-sync";
        QVERIFY(write(overrideBin, "#!/bin/sh\nexit 0\n"));
        QVERIFY(QFile::setPermissions(overrideBin, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        qputenv("CHITRA_SYNC_BIN", overrideBin.toUtf8());
        QCOMPARE(cli::findSyncExecutable(dir.path() + "/build"), overrideBin);
        qunsetenv("CHITRA_SYNC_BIN");
    }

    void catalogDbWalAndQueries() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));

        chitra::SourceInfo src;
        src.sourceId = "icloud";
        src.kind = "icloud";
        src.label = "Photos";
        QVERIFY(db.upsertSource(src));

        QVector<chitra::LightAsset> items;
        for (int i = 0; i < 3; ++i) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QString("a%1").arg(i);
            a.filename = QString("IMG_%1.JPG").arg(i);
            a.captureEpochMs = 1700000000000LL + i * 86400000LL;
            a.addedEpochMs = 1700000000000LL + i * 1000LL;
            a.localDay = 20261201 + i;
            a.flags = i == 1 ? chitra::FlagFavorite : chitra::FlagNone;
            items.push_back(a);
        }
        QVERIFY(fixtures::seedAssets(db, "icloud", items));

        const auto loaded = db.loadLightAssets("icloud", false);
        QCOMPARE(loaded.size(), 3);
        // Ordered newest-first.
        QCOMPARE(loaded[0].assetId, QString("a2"));
        QCOMPARE(loaded[2].assetId, QString("a0"));

        const auto favs = db.loadLightAssets("icloud", true);
        QCOMPARE(favs.size(), 1);
        QCOMPARE(favs[0].assetId, QString("a1"));
        QCOMPARE(db.countNewSince("icloud", 1700000000500LL), 2);
        qint64 newestAdded = 0;
        QCOMPARE(db.countNewSince("icloud", 1700000000500LL, &newestAdded), 2);
        QCOMPARE(newestAdded, 1700000002000LL);
        QCOMPARE(db.countNewSince("icloud", newestAdded, &newestAdded), 0);
        QCOMPARE(newestAdded, 0);
    }

    void cacheManagerTwoTierLruPinsThumbnails() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        // Budget 250 bytes for Tier 2 (display + originals); Tier 1 thumbs must stay pinned.
        chitra::CacheManager cache(&db, dir.filePath("cache"), 250);

        const QString thumbPath = cache.storeBytes("k_thumb", chitra::CacheTier::Thumb, "jpg", QByteArray(500, 'T'));
        QVERIFY(!thumbPath.isEmpty());
        QVERIFY(QFileInfo::exists(thumbPath));

        const QString orig1 = cache.storeBytes("k_orig1", chitra::CacheTier::Original, "heic", QByteArray(150, 'A'));
        QTest::qWait(15);
        const QString orig2 = cache.storeBytes("k_orig2", chitra::CacheTier::Display, "jpg", QByteArray(150, 'B'));

        QVERIFY(!orig1.isEmpty());
        QVERIFY(!orig2.isEmpty());
        // orig1 was oldest in Tier 2 and exceeded 250 bytes -> evicted from disk & DB.
        QVERIFY(!QFileInfo::exists(orig1));
        QVERIFY(QFileInfo::exists(orig2));
        // Tier 1 thumbnail is untouched despite being 500 bytes (> Tier 2 budget).
        QVERIFY(QFileInfo::exists(thumbPath));
        QCOMPARE(cache.thumbnailsBytes(), 500);
        QCOMPARE(cache.originalsTierBytes(), 150);
    }

    void cacheManagerNeverEvictsJustInsertedLargeOriginal() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 200);

        // Older smaller entry should be evicted, while a just-stored 500-byte original
        // (> 200-byte budget) must never evict itself.
        const QString oldOrig = cache.storeBytes("k_old", chitra::CacheTier::Original, "jpg", QByteArray(100, 'O'));
        QVERIFY(QFileInfo::exists(oldOrig));
        QTest::qWait(15);

        const QString largeOrig = cache.storeBytes("k_large", chitra::CacheTier::Original, "heic", QByteArray(500, 'L'));
        QVERIFY(!largeOrig.isEmpty());
        QVERIFY(!QFileInfo::exists(oldOrig));
        QVERIFY(QFileInfo::exists(largeOrig));
        QCOMPARE(cache.lookupPath("k_large", chitra::CacheTier::Original, false), largeOrig);

        // Registering an existing 500-byte original with enforceBudget=true must also protect itself.
        QTest::qWait(15);
        const QString rel = chitra::CacheManager::shardedRelPath(chitra::CacheTier::Original, "k_reg_large", "heic");
        const QString abs = QDir(dir.filePath("cache")).filePath(rel);
        QVERIFY(QDir().mkpath(QFileInfo(abs).absolutePath()));
        QVERIFY(write(abs, QByteArray(500, 'R')));

        const QString regPath = cache.registerExistingFile("k_reg_large", chitra::CacheTier::Original, rel, true);
        QCOMPARE(regPath, abs);
        QVERIFY(!QFileInfo::exists(largeOrig));
        QVERIFY(QFileInfo::exists(abs));
        QCOMPARE(cache.originalsTierBytes(), 500);
    }

    // Sign Out and Remove deletes a photo while its preview is being made: nothing may stay.
    // The thumbnail cap deletes the file too, but of a photo that stays: it keeps its preview.
    void cachePreviewOfADeletedFileIsTakenBack_data() {
        QTest::addColumn<bool>("photoStays");
        QTest::addColumn<QString>("key");
        QTest::newRow("library-removed") << false << "photo";
        QTest::newRow("thumbnail-evicted") << true << "photo";
        QTest::newRow("thumbnail-without-checksum-evicted") << true << "icloud|photo";
    }

    void cachePreviewOfADeletedFileIsTakenBack() {
        QFETCH(bool, photoStays);
        QFETCH(QString, key);
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 0);
        if (photoStays) {
            chitra::SourceInfo source;
            source.sourceId = "icloud";
            source.kind = "icloud";
            QVERIFY(db.upsertSource(source));
            chitra::LightAsset asset;
            asset.sourceId = source.sourceId;
            asset.assetId = "photo";
            if (!key.contains('|'))
                asset.thumbChecksum = key;
            QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
        }
        const QString photo = QFileInfo(dir.path()).canonicalFilePath() + "/photo.png";
        QVERIFY(writeTestImage(photo, QColor(220, 40, 20), 8000, 8000, QColorSpace::SRgb));
        std::atomic<bool> done{false};
        bool deletedWhileOpen = false;
        std::thread deleter([&] {
            while (!done && !deletedWhileOpen) {
                const auto open = QDir("/proc/self/fd").entryInfoList(QDir::Files | QDir::System | QDir::NoDotAndDotDot);
                deletedWhileOpen = std::any_of(open.cbegin(), open.cend(), [&](const QFileInfo &fd) {
                    return fd.symLinkTarget() == photo;
                }) && QFile::remove(photo);
            }
        });
        const QString preview = cache.ensurePreview(key, photo);
        done = true;
        deleter.join();
        QVERIFY(deletedWhileOpen);
        QCOMPARE(!preview.isEmpty(), photoStays);
        if (photoStays) {
            QVERIFY(QFileInfo::exists(preview));
            return;
        }
        QVERIFY(cache.lookupPath(key, chitra::CacheTier::Preview, false).isEmpty());
        QVERIFY(!QDirIterator(dir.filePath("cache"), QDir::Files, QDirIterator::Subdirectories).hasNext());
    }

    void cachePreviewIsBoundedRecognizableAndRetained() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 0);
        const QString photo = dir.filePath("photo.png");
        QVERIFY(writeTestImage(photo, QColor(220, 40, 20), 1600, 900, QColorSpace::DisplayP3));
        const QString preview = cache.ensurePreview("photo", photo);
        QVERIFY(!preview.isEmpty());
        const QImage pixels(preview);
        QCOMPARE(pixels.width(), 192);
        QCOMPARE(pixels.height(), 108);
        QVERIFY(pixels.pixelColor(96, 54).red() > 180);
        QCOMPARE(cache.lookupPath("photo", chitra::CacheTier::Preview, false), preview);
        QCOMPARE(cache.clearOriginalsTier(), 0);
        QVERIFY(QFileInfo::exists(preview));
        QCOMPARE(cache.originalsTierBytes(), 0);
        QCOMPARE(cache.thumbnailsBytes(), 0);
        QVERIFY(cache.ensurePreview("missing", dir.filePath("missing")).isEmpty());
        QVERIFY(write(preview, "broken"));
        QCOMPARE(cache.ensurePreview("photo", photo), preview);
        QVERIFY(!QImage(preview).isNull());
        const QByteArray jpeg = readFile(preview);
        QVERIFY(write(preview, jpeg.left(16)));
        QVERIFY(QImageReader(preview).canRead()); // header alone is insufficient
        QCOMPARE(cache.ensurePreview("photo", photo), preview);
        QVERIFY(!QImage(preview).isNull());
        const QString panorama = dir.filePath("panorama.png");
        QVERIFY(writeTestImage(panorama, Qt::green, 4000, 40));
        const QImage narrow(cache.ensurePreview("panorama", panorama));
        QCOMPARE(narrow.width(), 192);
        QVERIFY(narrow.height() <= 2);
        const QString source = cache.storeBytes("transient", chitra::CacheTier::PreviewSource, "jpg", readFile(photo));
        QVERIFY(!source.isEmpty());
        QVERIFY(!cache.ensurePreview("transient", source).isEmpty());
        QVERIFY(cache.discardPreviewSource("transient"));
        QVERIFY(!QFileInfo::exists(source));
        QVERIFY(!cache.lookupPath("transient", chitra::CacheTier::Preview, false).isEmpty());
    }

    void missingPreviewEntryRecoversOnPreparation_data() {
        QTest::addColumn<bool>("corrupt");
        QTest::newRow("missing") << false;
        QTest::newRow("corrupt") << true;
    }

    void missingPreviewEntryRecoversOnPreparation() {
        QFETCH(bool, corrupt);
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db"), root = dir.filePath("cache");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::SourceInfo info;
        info.sourceId = "icloud";
        info.kind = "icloud";
        QVERIFY(db.upsertSource(info));
        chitra::LightAsset asset;
        asset.sourceId = "icloud";
        asset.assetId = "photo";
        asset.thumbChecksum = "thumb-photo";
        QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
        chitra::CacheManager cache(&db, root);
        const QString photo = dir.filePath("image.png");
        QVERIFY(writeTestImage(photo, Qt::red, 640, 480));
        const QString thumbnail = cache.storeBytes("thumb-photo", chitra::CacheTier::Thumb, "jpg", readFile(photo));
        const QString preview = cache.ensurePreview("thumb-photo", thumbnail);
        QVERIFY(!preview.isEmpty());
        if (corrupt)
            QVERIFY(write(preview, readFile(preview).left(16)));
        else
            QVERIFY(QFile::remove(preview));
        int networkRequests = 0;
        chitra::ThumbImageProvider provider(&db, &cache,
            [&](const QString &, const QString &, chitra::CacheTier, bool) { ++networkRequests; }, {});
        const auto response = requestImage(&provider, "preview/icloud|photo", QSize(192, 192));
        QVERIFY(response->errorString().isEmpty());
        QCOMPARE(networkRequests, 0); // the preview layer never downloads
        QVERIFY(!db.hasCacheEntry("thumb-photo", chitra::CacheTier::Preview));
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        QSignalSpy needed(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        prep.setEnabled(true);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(needed.size(), 0);
        const QImage repaired(preview);
        QVERIFY(!repaired.isNull());
        QVERIFY(repaired.pixelColor(80, 60).red() > 240);
    }

    void cacheManagerConvertsDisplayP3ToSrgb() {
        QTemporaryDir dir;
        const QString p3File = dir.filePath("p3.png");
        QVERIFY(writeTestImage(p3File, QColor(220, 40, 20), 64, 48, QColorSpace::DisplayP3));

        const QImage decoded = chitra::CacheManager::decodeImage(p3File, QSize(32, 32));
        QVERIFY(!decoded.isNull());
        QCOMPARE(decoded.colorSpace(), QColorSpace(QColorSpace::SRgb));
    }

    // F1.2: the viewer's read-ahead decides from the header whether a neighbour fits beside
    // the photo on screen, so the estimate must match the decoded image, whatever its shape,
    // EXIF rotation, scaling and aspect mode.
    void cacheManagerEstimatesTheBytesItDecodes() {
        QTemporaryDir dir;
        QList<QString> files;
        for (const QSize &size : {QSize(400, 300), QSize(300, 400), QSize(120, 90)}) {
            const QString png = dir.filePath(QStringLiteral("%1x%2.png").arg(size.width()).arg(size.height()));
            QVERIFY(writeTestImage(png, QColor(40, 120, 200), size.width(), size.height()));
            files << png;
        }
        QByteArray jpeg;
        {
            QBuffer buf(&jpeg);
            QVERIFY(buf.open(QIODevice::WriteOnly));
            QVERIFY(zoomPattern(400, 240).save(&buf, "JPEG", 90));
        }
        for (int exif : {1, 6, 8}) {
            const QString path = dir.filePath(QStringLiteral("o%1.jpg").arg(exif));
            QVERIFY(write(path, jpegWithExifOrientation(jpeg, exif)));
            files << path;
        }
        for (const QString &file : std::as_const(files)) {
            for (const QSize &target : {QSize(), QSize(200, 200), QSize(250, 100), QSize(1000, 1000)}) {
                for (Qt::AspectRatioMode mode : {Qt::KeepAspectRatioByExpanding, Qt::KeepAspectRatio}) {
                    const QImage img = chitra::CacheManager::decodeImage(file, target, mode);
                    QVERIFY(!img.isNull());
                    QVERIFY2(chitra::CacheManager::decodedBytes(file, target, mode) == img.sizeInBytes(),
                             qPrintable(QStringLiteral("%1 at %2x%3, mode %4")
                                            .arg(QFileInfo(file).fileName())
                                            .arg(target.width())
                                            .arg(target.height())
                                            .arg(int(mode))));
                }
            }
        }
        QCOMPARE(chitra::CacheManager::decodedBytes(dir.filePath("missing.png"), QSize(200, 200)), qint64(-1));
    }

    void cacheManagerDecodesAWebPOriginal() {
        // WebP photos sync as photos (#275); the viewer and exports decode them through this path.
        // qt6-imageformats is a runtime dependency, so the plugin must exist.
        QTemporaryDir dir;
        QImage src(64, 48, QImage::Format_RGB32);
        src.fill(QColor(20, 40, 220));
        for (int y = 0; y < 24; ++y)
            for (int x = 0; x < 32; ++x)
                src.setPixelColor(x, y, QColor(220, 30, 30));
        const QString file = dir.filePath("photo.webp");
        QVERIFY(src.save(file, "WEBP", 100)); // quality 100 is lossless
        const QImage decoded = chitra::CacheManager::decodeImage(file);
        QCOMPARE(decoded.size(), src.size());
        QCOMPARE(decoded.pixelColor(8, 8), QColor(220, 30, 30));
        QCOMPARE(decoded.pixelColor(56, 40), QColor(20, 40, 220));
    }

    void photoRowModelScalesToFiftyThousandAssets() {
        QVector<chitra::LightAsset> items;
        items.reserve(50000);
        for (int i = 0; i < 50000; ++i) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QString::number(i);
            const int dayOffset = i / 50; // 1,000 distinct days
            const QDate d = QDate(2026, 12, 9).addDays(-dayOffset);
            a.localDay = d.year() * 10000 + d.month() * 100 + d.day();
            a.captureEpochMs = QDateTime(d, QTime(12, 0)).toMSecsSinceEpoch() - (i % 50) * 1000;
            items.push_back(std::move(a));
        }

        chitra::PhotoRowModel model;
        model.setColumns(5);
        QElapsedTimer timer;
        timer.start();
        model.setAssets(std::move(items));
        const qint64 buildMs = timer.elapsed();

        QCOMPARE(model.totalAssets(), 50000);
        // 1,000 days * (1 header + 10 rows of 5) = 11,000 flattened rows.
        QCOMPARE(model.rowCount(), 11000);
        QVERIFY(model.dateBuckets().size() >= 30);
        QCOMPARE(model.rowForAssetIndex(0), 1);
        QCOMPARE(model.rowForAssetIndex(50), 12);
        QVERIFY2(buildMs < 1500, qPrintable(QString("50k row build took %1ms").arg(buildMs)));

        // Recomputing layout on window resize must stay fast.
        timer.restart();
        model.setColumns(8);
        QVERIFY2(timer.elapsed() < 500, qPrintable(QString("50k resize rebuild took %1ms").arg(timer.elapsed())));
        QCOMPARE(model.rowForAssetIndex(0), 1);
    }

    void photoRowModelAppendsWithoutReset() {
        QVector<chitra::LightAsset> initial;
        for (int i = 0; i < 4; ++i) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QString("new_%1").arg(i);
            a.localDay = 20261209;
            a.captureEpochMs = 1700001000000LL - i * 1000;
            initial.push_back(a);
        }

        chitra::PhotoRowModel model;
        model.setColumns(4);
        model.setAssets(initial);
        QCOMPARE(model.rowCount(), 2); // 1 header + 1 row of 4

        QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
        QSignalSpy insertSpy(&model, &QAbstractItemModel::rowsInserted);

        // Append an older day (as newest-first crawl does): must use rowsInserted, NEVER modelReset!
        QVector<chitra::LightAsset> expanded = initial;
        for (int i = 0; i < 3; ++i) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QString("old_%1").arg(i);
            a.localDay = 20261208;
            a.captureEpochMs = 1700000000000LL - i * 1000;
            expanded.push_back(a);
        }
        model.setAssets(expanded);

        QCOMPARE(resetSpy.count(), 0);
        QCOMPARE(insertSpy.count(), 1);
        QCOMPARE(model.rowCount(), 4);
    }

    void photoRowModelPreservesColumnAcrossDateHeaders() {
        QVector<chitra::LightAsset> items;
        auto pushDay = [&](int localDay, int count) {
            for (int i = 0; i < count; ++i) {
                chitra::LightAsset a;
                a.sourceId = QStringLiteral("icloud");
                a.assetId = QStringLiteral("%1_%2").arg(localDay).arg(i);
                a.localDay = localDay;
                a.captureEpochMs = static_cast<qint64>(localDay) * 10000LL - i;
                items.push_back(std::move(a));
            }
        };
        // 4 columns:
        // Day 1 (7 items): row 0 header, row 1 [0..3], row 2 [4..6] (partial row, cols 0..2)
        // Day 2 (4 items): row 3 header, row 4 [7..10] (cols 0..3)
        // Day 3 (2 items): row 5 header, row 6 [11..12] (cols 0..1)
        pushDay(20261209, 7);
        pushDay(20261208, 4);
        pushDay(20261207, 2);

        chitra::PhotoRowModel model;
        model.setColumns(4);
        model.setAssets(std::move(items));

        // Start in col 2 of row 1 (index 2) -> step down into partial row 2, col 2 (index 6).
        QCOMPARE(model.moveRowPreservingColumn(2, 1), 6);
        // Step down across Day 2 date header -> must land in row 4, col 2 (index 9).
        QCOMPARE(model.moveRowPreservingColumn(6, 1), 9);
        // Step back up across Day 2 date header -> returns to partial row 2, col 2 (index 6).
        QCOMPARE(model.moveRowPreservingColumn(9, -1), 6);
        // Step down into shorter Day 3 row (only 2 items) -> clamps to last column (index 12).
        QCOMPARE(model.moveRowPreservingColumn(9, 1), 12);
    }


    // F0.8: a column change at 300k recomputes the layout in under the 10 ms budget without a
    // model reset, and the rows it produces match the layout's definition.
    void photoRowModelColumnChangeIsIncrementalAt300k() {
        constexpr int kAssets = 300000;
        QVector<chitra::LightAsset> items;
        items.reserve(kAssets);
        // Uneven days (1..120 photos) over ~13 years, like the bench library.
        QDate day(2026, 12, 9);
        int dayIndex = 0;
        while (items.size() < kAssets) {
            const int perDay = qMin(1 + (dayIndex * 37) % 120, kAssets - int(items.size()));
            for (int k = 0; k < perDay; ++k) {
                chitra::LightAsset a;
                a.sourceId = QStringLiteral("icloud");
                a.assetId = QString::number(items.size());
                a.localDay = dayNumber(day);
                a.captureEpochMs = qint64(dayIndex) * -86400000LL - k;
                items.push_back(std::move(a));
            }
            day = day.addDays(-1 - (dayIndex % 3));
            ++dayIndex;
        }
        // Day sizes, for the reference layout below.
        QVector<int> dayCounts;
        for (int i = 0; i < items.size(); ++i) {
            if (i == 0 || items[i].localDay != items[i - 1].localDay)
                dayCounts.push_back(0);
            ++dayCounts.last();
        }

        chitra::PhotoRowModel model;
        model.setColumns(5);
        model.setAssets(items);
        QCOMPARE(model.totalAssets(), kAssets);

        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QVector<double> timings;
        for (int cols : {8, 3, 7, 6, 4, 9, 5}) {
            QElapsedTimer timer;
            timer.start();
            model.setColumns(cols);
            timings.push_back(timer.nsecsElapsed() / 1e6);

            int expectedRows = 0;
            for (int n : dayCounts)
                expectedRows += 1 + (n + cols - 1) / cols;
            QCOMPARE(model.rowCount(), expectedRows);
            // Spot-check asset -> row -> asset round trips across the library.
            for (int i : {0, 1, 4, 5, 1234, 150000, 299998, kAssets - 1}) {
                const int row = model.rowForAssetIndex(i);
                QVERIFY(row > 0);
                const int start = model.data(model.index(row), chitra::PhotoRowModel::RowStartIndexRole).toInt();
                QCOMPARE(model.assetIndexAt(row, i - start), i);
                QVERIFY(!model.data(model.index(row), chitra::PhotoRowModel::IsHeaderRole).toBool());
            }
        }
        QCOMPARE(resets.count(), 0);
        std::sort(timings.begin(), timings.end());
#ifdef NDEBUG
        QVERIFY2(timings.last() < kLayoutBlowupGuardMs,
                 qPrintable(QStringLiteral("300k column change took %1 ms (max), blowup guard %2 ms")
                                .arg(timings.last()).arg(kLayoutBlowupGuardMs)));
#else
        qInfo("300k column change took %.1f ms (max); not asserted in Debug builds", timings.last());
#endif
    }

    // All (dense) has no day rows to line up, but a reset would still send the grid to the top:
    // rows come and go at the first photo that differs, and none above it changes.
    void photoRowModelDenseUpdatesNeverReset() {
        constexpr int kColumns = 4;
        QVector<chitra::LightAsset> current;
        for (int d = 0; d < 5; ++d) {
            for (int k = 0; k < 9; ++k)
                current.push_back(lightAsset(QStringLiteral("p%1-%2").arg(d).arg(k), 20261130 - d, 1000000 - d * 100 - k));
        }
        auto denseRows = [](const QVector<chitra::LightAsset> &assets) {
            chitra::PhotoRowModel ref;
            ref.setColumns(kColumns);
            ref.setDenseMode(true);
            ref.setAssets(assets);
            return modelRows(ref);
        };
        chitra::PhotoRowModel model;
        model.setColumns(kColumns);
        model.setDenseMode(true);
        model.setAssets(current); // 45 photos: 12 rows, the last with one photo
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);

        auto step = [&](const char *what, int firstRow, int rowsAdded, const std::function<void(QVector<chitra::LightAsset> &)> &change) {
            const int before = model.rowCount();
            change(current);
            sortGridOrder(current);
            inserted.clear();
            removed.clear();
            changed.clear();
            QVERIFY2(model.setAssets(current), what);
            QCOMPARE(modelRows(model), denseRows(current));
            QCOMPARE(model.rowCount(), before + rowsAdded);
            QCOMPARE(inserted.count(), rowsAdded > 0 ? 1 : 0);
            QCOMPARE(removed.count(), rowsAdded < 0 ? 1 : 0);
            for (const QSignalSpy *spy : {&inserted, &removed})
                if (!spy->isEmpty())
                    QCOMPARE(spy->first().at(1).toInt(), firstRow);
            if (firstRow < model.rowCount())
                QCOMPARE(changed.first().at(0).toModelIndex().row(), firstRow);
        };

        step("a delete that empties the last row", 5, -1, [](auto &v) { v.removeAt(22); });
        step("a delete inside a day", 5, 0, [](auto &v) { v.removeAt(22); });
        step("a whole day gone", 2, -2, [](auto &v) { v.remove(9, 9); });
        step("newer photos", 0, 2, [](auto &v) {
            for (int k = 0; k < 10; ++k)
                v.push_back(lightAsset(QStringLiteral("new-%1").arg(k), 20261205, 9000000 - k));
        });
        const int end = int(current.size()) / kColumns;
        step("older photos", end, 2, [](auto &v) {
            for (int k = 0; k < 8; ++k)
                v.push_back(lightAsset(QStringLiteral("old-%1").arg(k), 20261001, 500 - k));
        });
        step("the last photos go", int(current.size() - 8) / kColumns, -2, [](auto &v) { v.remove(v.size() - 8, 8); });
        QCOMPARE(resets.count(), 0);
    }

    // F0.8: catalog changes become inserts/removes at the right rows, never a reset; every
    // intermediate state is consistent; the result equals a model built from scratch.
    void photoRowModelIncrementalUpdatesMatchFullRebuild() {
        constexpr int kColumns = 4;
        QVector<chitra::LightAsset> current;
        for (int d = 0; d < 12; ++d) {
            for (int k = 0; k < 1 + (d * 5) % 9; ++k)
                current.push_back(lightAsset(QStringLiteral("p%1-%2").arg(d).arg(k), 20261130 - d, 1000000 - d * 100 - k));
        }
        chitra::PhotoRowModel model;
        model.setColumns(kColumns);
        model.setAssets(current);
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);

        // Between any two signals, every row must resolve to real data.
        int inconsistent = 0;
        auto checkAll = [&] {
            for (int r = 0; r < model.rowCount(); ++r) {
                if (!model.data(model.index(r), chitra::PhotoRowModel::LocalDayRole).isValid())
                    ++inconsistent;
            }
        };
        connect(&model, &QAbstractItemModel::rowsInserted, this, checkAll);
        connect(&model, &QAbstractItemModel::rowsRemoved, this, checkAll);
        connect(&model, &QAbstractItemModel::rowsAboutToBeInserted, this, checkAll);
        connect(&model, &QAbstractItemModel::rowsAboutToBeRemoved, this, checkAll);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);

        auto step = [&](const char *what, const std::function<void(QVector<chitra::LightAsset> &)> &change) {
            change(current);
            sortGridOrder(current);
            inserted.clear();
            removed.clear();
            QVERIFY2(model.setAssets(current), what);
            QCOMPARE(modelRows(model), referenceRows(current, kColumns));
            QVERIFY2(inconsistent == 0, what);
        };

        // A crawl page: two older days at the end -> one insert at the old row count.
        const int rowsBefore = model.rowCount();
        step("older days appended", [](auto &v) {
            for (int k = 0; k < 6; ++k)
                v.push_back(lightAsset(QStringLiteral("old-%1").arg(k), 20261001 - k / 3, 500 - k));
        });
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(inserted.first().at(1).toInt(), rowsBefore);

        // New photos on a new newest day -> rows inserted at the very top.
        step("new day at the top", [](auto &v) {
            for (int k = 0; k < 5; ++k)
                v.push_back(lightAsset(QStringLiteral("new-%1").arg(k), 20261205, 9000000 - k));
        });
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(inserted.first().at(1).toInt(), 0); // header + 2 tile rows at row 0
        QCOMPARE(inserted.first().at(2).toInt(), 2);
        QCOMPARE(removed.count(), 0);

        // One more photo on that day -> it grows by one tile row inside the day.
        step("photo added to a day", [](auto &v) { v.push_back(lightAsset("new-5", 20261205, 8999000)); });
        QCOMPARE(inserted.count(), 0); // 6 photos still fit 2 rows of 4
        step("two more", [](auto &v) {
            v.push_back(lightAsset("new-6", 20261205, 8998000));
            v.push_back(lightAsset("new-7", 20261205, 8997000));
            v.push_back(lightAsset("new-8", 20261205, 8996000));
        });
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(inserted.first().at(1).toInt(), 3);

        // A favorite flag changes in the middle: data only, no structure.
        step("favorite flag", [](auto &v) {
            for (auto &a : v)
                if (a.assetId == "p5-0")
                    a.flags = chitra::FlagFavorite;
        });
        QCOMPARE(inserted.count() + removed.count(), 0);

        // A whole day deleted in the middle, and a photo removed from another day.
        step("day removed and photo removed", [](auto &v) {
            v.erase(std::remove_if(v.begin(), v.end(), [](const chitra::LightAsset &a) {
                        return a.assetId.startsWith("p3-") || a.assetId == "p7-0";
                    }), v.end());
        });
        QVERIFY(removed.count() >= 1);

        // Several separate changes at once.
        step("mixed", [](auto &v) {
            v.push_back(lightAsset("mix-a", 20261128, 999000));
            v.push_back(lightAsset("mix-b", 20261120, 999000));
            v.erase(std::remove_if(v.begin(), v.end(), [](const chitra::LightAsset &a) {
                        return a.assetId.startsWith("p9-");
                    }), v.end());
        });
        QCOMPARE(resets.count(), 0);
    }

    // F0.8: the loader posts the full day skeleton, counts and newest rows first, fills the
    // rest without moving any row, and finds inserts (rowid delta), updates (verify) and
    // deletes (count check) against the database.
    void catalogLoaderSkeletonFirstThenDeltaAndVerify() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> seed = syncRows("a", QDate(2026, 11, 30), 100, 50); // 5,000 photos
        QVERIFY(seedICloudCatalog(dbPath, seed));

        chitra::CatalogLoader loader(dbPath);
        QVector<chitra::CatalogLoader::Message> messages;
        loader.setHandler([&](chitra::CatalogLoader::Message &&m) { messages.push_back(std::move(m)); });
        chitra::PhotoRowModel model;
        model.setColumns(6);
        const chitra::CatalogFilter all;

        loader.startFullLoad(1, all, 0, 0);
        QVERIFY(loader.waitAndDeliver(10000));
        QCOMPARE(messages.first().kind, chitra::CatalogLoader::Message::Kind::FirstPart);
        chitra::SnapshotPtr snap = messages.first().snapshot;
        QCOMPARE(snap->size(), 5000);
        QCOMPARE(snap->days.size(), 100);
        QCOMPARE(snap->loaded, chitra::CatalogLoader::kFirstPartRows);
        QCOMPARE(messages.first().counts.all, 5000);
        model.resetSnapshot(snap);
        const int rows = model.rowCount();
        const QVariantList buckets = model.dateBuckets();
        // Keys and navigation work across rows that haven't loaded yet.
        QVERIFY(model.moveRowPreservingColumn(0, 600) > chitra::CatalogLoader::kFirstPartRows);
        QVERIFY(!model.isLoaded(4999));

        QSignalSpy structure(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removedRows(&model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QTRY_VERIFY(std::any_of(messages.cbegin(), messages.cend(), [](const auto &m) {
            return m.kind == chitra::CatalogLoader::Message::Kind::LoadDone;
        }));
        for (auto &m : messages) {
            if (m.kind == chitra::CatalogLoader::Message::Kind::Chunk)
                model.fillLoaded(m.from, *m.snapshot);
            if (m.kind == chitra::CatalogLoader::Message::Kind::LoadDone)
                QVERIFY(m.consistent);
        }
        QCOMPARE(model.loadedCount(), 5000);
        QCOMPARE(model.rowCount(), rows);
        QCOMPARE(model.dateBuckets(), buckets);
        QCOMPARE(structure.count() + removedRows.count() + resets.count(), 0);

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        QCOMPARE(modelRows(model), referenceRows(db.loadLightAssets(), 6));
        const auto record = [](const chitra::LightAsset &a) {
            return QStringList{a.sourceId, a.assetId, a.filename, a.thumbChecksum, a.editedChecksum, a.originalChecksum,
                               QString::number(a.captureEpochMs), QString::number(a.addedEpochMs), QString::number(a.localDay),
                               QString::number(a.width), QString::number(a.height), QString::number(a.flags)};
        };
        // The first photo whose text or numbers aren't the catalog's; empty when all are.
        const auto wrongRecord = [&] {
            const QVector<chitra::LightAsset> stored = db.loadLightAssets();
            if (stored.size() != model.totalAssets())
                return QString("%1 photos, not %2").arg(model.totalAssets()).arg(stored.size());
            for (int i = 0; i < stored.size(); ++i) {
                if (record(model.assetDetail(i)) != record(stored[i]))
                    return QString("%1: %2").arg(i).arg(record(model.assetDetail(i)).join(' '));
            }
            return QString();
        };
        QCOMPARE(wrongRecord(), QString());
        const auto arenas = [&] { return model.snapshot()->text.arenas(); };
        const QVector<QByteArray> loadedArenas = arenas();
        QCOMPARE(loadedArenas.size(), 2); // the first part's and the chunk's

        auto update = [&](bool verify) {
            messages.clear();
            loader.startUpdate(1, all, 0, 0, model.snapshot(), verify);
            if (!loader.waitAndDeliver(10000) || messages.isEmpty())
                return chitra::CatalogLoader::Message();
            chitra::CatalogLoader::Message m = std::move(messages.first());
            if (m.changed)
                model.applyUpdate(m.snapshot, m.runs, m.reset);
            else
                model.adoptEquivalentSnapshot(m.snapshot);
            return m;
        };

        // Inserts (a crawl page and photos from today) come through the rowid delta.
        QVector<SyncRow> fresh = syncRows("b", QDate(2026, 12, 8), 2, 3);
        fresh += syncRows("c", QDate(2026, 6, 1), 1, 4);
        QVERIFY(execSql(dbPath, syncUpsertSql(fresh)));
        auto m = update(false);
        QVERIFY(m.changed);
        QVERIFY(!m.reset);
        QCOMPARE(m.counts.all, 5010);
        QCOMPARE(modelRows(model), referenceRows(db.loadLightAssets(), 6));
        QCOMPARE(wrongRecord(), QString());
        // The new photos' text is in an arena of its own; the others are the very same.
        QCOMPARE(arenas().size(), 3);
        QVERIFY(arenas().at(0).constData() == loadedArenas.at(0).constData()); // QCOMPARE would compare the text
        QVERIFY(arenas().at(1).constData() == loadedArenas.at(1).constData());

        // An in-place update keeps its rowid and the count: the delta doesn't see it...
        SyncRow fav = seed.at(10);
        fav.favorite = true;
        QVERIFY(execSql(dbPath, syncUpsertSql({fav})));
        m = update(false);
        QVERIFY(!m.changed);
        QCOMPARE(m.counts.favorites, 1);
        // ...and the verify pass (sync idle, local rescans) does.
        m = update(true);
        QVERIFY(m.changed);
        QVERIFY(!m.reset);
        QCOMPARE(modelRows(model), referenceRows(db.loadLightAssets(), 6));
        QCOMPARE(wrongRecord(), QString());
        // Read again without a change, into arenas of its own: the same photos.
        m = update(true);
        QVERIFY(!m.changed);
        // An edit changes only a photo's text.
        QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 1, edited_checksum = 'e-1' WHERE asset_id = '"
                                    + seed.at(4000).id.toUtf8() + "';"));
        QVERIFY(update(true).changed);
        QVERIFY(execSql(dbPath, "UPDATE assets SET edited_checksum = 'e-2' WHERE asset_id = '" + seed.at(4000).id.toUtf8() + "';"));
        QVERIFY(update(true).changed);
        QCOMPARE(model.assetDetail(model.indexForKey("icloud|" + seed.at(4000).id)).editedChecksum, QString("e-2"));
        QCOMPARE(wrongRecord(), QString());

        // A tombstone changes the count, so even a delta falls back to reading everything.
        SyncRow gone = seed.at(20);
        gone.deleted = true;
        QVERIFY(execSql(dbPath, syncUpsertSql({gone})));
        m = update(false);
        QVERIFY(m.changed);
        QCOMPARE(model.totalAssets(), 5009);
        QCOMPARE(modelRows(model), referenceRows(db.loadLightAssets(), 6));
        QCOMPARE(wrongRecord(), QString());
        QCOMPARE(resets.count(), 0);
    }

    // #523: each chunk of a full load replaces the text of the snapshot on screen with that of the
    // whole load so far, so the photos already there must read the same after every one of them.
    void chunksKeepTheTextOfPhotosAlreadyLoaded() {
        constexpr int kSecondChunk = chitra::CatalogLoader::kFirstPartRows + chitra::CatalogLoader::kChunkRows;
        constexpr int kPhotos = kSecondChunk + 100;
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, {}));
        // Photo i of the grid, in SQL. Uploads, a source of their own, start in the second chunk.
        const QByteArray photos = "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < "
            + QByteArray::number(kPhotos) + "), p AS (SELECT i, printf('%05d', i) AS id, "
            "CASE WHEN i > " + QByteArray::number(kSecondChunk) + " AND i % 2 THEN 'upload' ELSE 'icloud' END AS source FROM n) ";
        QVERIFY(execSql(dbPath, "BEGIN;"
            "INSERT INTO sources (source_id, kind, label) VALUES ('upload', 'upload', 'Uploads');"
            + photos + "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum, thumb_checksum) "
            "SELECT source, 'm' || id, 'IMG_' || id || '.HEIC', 'image', 4032, 3024, 'o' || id, 't' || id FROM p;"
            + photos + "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, added_epoch_ms, "
            "has_adjustments, edited_checksum) SELECT source, 'a' || id, 'PrimarySync', 'm' || id, 1765000000000 - i, "
            "20261130 - i / 10000, 1, i % 3 = 0, CASE WHEN i % 3 = 0 THEN 'e' || id ELSE '' END FROM p;"
            "COMMIT;"));

        chitra::CatalogLoader loader(dbPath);
        chitra::PhotoRowModel model;
        QVector<int> starts; // of each delivery
        bool done = false;
        loader.setHandler([&](chitra::CatalogLoader::Message &&m) {
            if (m.kind == chitra::CatalogLoader::Message::Kind::FirstPart)
                model.resetSnapshot(m.snapshot);
            else if (m.kind == chitra::CatalogLoader::Message::Kind::Chunk)
                model.fillLoaded(m.from, *m.snapshot);
            done = m.kind == chitra::CatalogLoader::Message::Kind::LoadDone;
            if (!done)
                starts << m.from;
        });
        loader.startFullLoad(1, {}, 0, 0);
        while (!done) {
            QVERIFY(loader.waitAndDeliver(10000)); // one message at a time
            // Every photo loaded so far, so the first part and both sides of each boundary too.
            for (int i = 0; i < model.loadedCount(); ++i) {
                const QString id = QString("%1").arg(i, 5, 10, QLatin1Char('0'));
                const QString source = i > kSecondChunk && i % 2 ? "upload" : "icloud";
                const chitra::LightAsset a = model.assetDetail(i);
                if (a.sourceId != source || a.assetId != "a" + id || a.filename != "IMG_" + id + ".HEIC"
                    || a.thumbChecksum != "t" + id || a.originalChecksum != "o" + id
                    || a.editedChecksum != (i % 3 ? QString() : "e" + id))
                    QFAIL(qPrintable(QString("after delivery %1, photo %2 reads %3 %4 %5 %6 %7 %8").arg(starts.size()).arg(i)
                                         .arg(a.sourceId, a.assetId, a.filename, a.thumbChecksum, a.editedChecksum, a.originalChecksum)));
            }
        }
        QCOMPARE(starts, QVector<int>({0, chitra::CatalogLoader::kFirstPartRows, kSecondChunk}));
        QCOMPARE(model.loadedCount(), kPhotos);
        QCOMPARE(model.snapshot()->text.arenas().size(), 3);
    }

    // #523: snapshots share their photos' text; many small syncs must neither copy it all, nor
    // change what an older snapshot shows, nor pile up arenas.
    void mergedSnapshotsShareTheirText() {
        const auto photo = [](const char *source, int n) {
            chitra::LightAsset a;
            a.sourceId = source;
            a.assetId = QString("p%1").arg(n, 6, 10, QLatin1Char('0'));
            a.filename = QString("IMG_%1.HEIC").arg(n);
            a.thumbChecksum = QString(500, QLatin1Char('t')) + a.assetId;
            a.originalChecksum = "o-" + a.assetId;
            if (n % 7 == 0)
                a.editedChecksum = "e-" + a.assetId;
            a.captureEpochMs = 1000LL * n;
            a.localDay = 20200101 + n / 10000;
            return a;
        };
        const char *sources[] = {"icloud", "icloud_shared", "upload"};
        chitra::SnapshotPtr snap = chitra::makeSnapshot();
        constexpr int kFirst = 12000; // over one arena of text
        for (int n = kFirst; n-- > 0;)
            snap->add(photo("icloud", n));
        snap->loaded = snap->size();
        snap->rebuildDays();
        const chitra::SnapshotPtr first = snap;
        const QVector<QByteArray> firstArenas = first->text.arenas();
        QCOMPARE(firstArenas.size(), 2);

        constexpr int kMerges = 600, kEach = 20;
        for (int m = 0; m < kMerges; ++m) {
            chitra::GridPhotos inserted;
            for (int k = 0; k < kEach; ++k)
                inserted.add(photo(sources[k % 3], kFirst + m * kEach + k));
            QSet<int> touched;
            const chitra::SnapshotPtr next = chitra::mergeInserted(*snap, inserted, &touched);
            // All but the last, partly filled arena are the same memory.
            const auto &before = snap->text.arenas(), &after = next->text.arenas();
            QVERIFY(after.size() == before.size() || after.size() == before.size() + 1);
            for (int i = 0; i + 1 < before.size(); ++i)
                QVERIFY(after[i].constData() == before[i].constData()); // QCOMPARE would compare the text
            QCOMPARE(chitra::changedDays(*snap, *next), touched);
            snap = next;
        }
        QCOMPARE(snap->size(), kFirst + kMerges * kEach);
        qsizetype text = 0;
        for (const QByteArray &arena : snap->text.arenas())
            text += arena.size();
        QCOMPARE(snap->text.arenas().size(), text / chitra::GridText::kArenaBytes + 1); // none left half empty

        // Newest first, each with its own text and source; the first snapshot is as it was.
        for (int i = 0; i < snap->size(); ++i) {
            const int n = snap->size() - 1 - i;
            const chitra::LightAsset want = photo(n < kFirst ? "icloud" : sources[(n - kFirst) % kEach % 3], n);
            const chitra::LightAsset got = snap->photo(i).toLightAsset();
            if (got.compositeKey() != want.compositeKey() || got.filename != want.filename
                || got.thumbChecksum != want.thumbChecksum || got.editedChecksum != want.editedChecksum
                || got.originalChecksum != want.originalChecksum)
                QFAIL(qPrintable(QString("photo %1 is %2").arg(n).arg(got.compositeKey())));
            if (n < kFirst && first->photo(kFirst - 1 - n) != snap->photo(i))
                QFAIL(qPrintable(QString("photo %1 differs from the first snapshot's").arg(n)));
        }
        QCOMPARE(first->text.arenas(), firstArenas);
    }

    // #523: what GridAsset packs must read back exactly, or stay within its field.
    void gridAssetsKeepTheirNumbers() {
        const auto sized = [](int w, int h) {
            chitra::GridAsset a;
            a.setSize(w, h);
            return QSize(a.width, a.height);
        };
        QCOMPARE(sized(4032, 3024), QSize(4032, 3024));
        QCOMPARE(sized(65535, 65535), QSize(65535, 65535));
        QCOMPARE(sized(65536, 32768), QSize(65535, 32767)); // the same shape, never wrapped to 0
        QCOMPARE(sized(20000, 200000), QSize(6553, 65535));
        QCOMPARE(sized(1000000, 1), QSize(65535, 1));
        QCOMPARE(sized(0, 0), QSize(0, 0));
        QCOMPARE(sized(-5, 10), QSize(0, 10));

        chitra::GridAsset a;
        QVERIFY(!a.isLoaded());
        for (const qint64 ms : {qint64(0), qint64(1), qint64(1765000000999LL), (qint64(1) << 42) - 1}) {
            a.setAddedEpochMs(ms);
            QCOMPARE(qint64(a.addedEpochMs), ms);
        }
        a.setAddedEpochMs(-1);
        QCOMPARE(qint64(a.addedEpochMs), 0);
        a.setAddedEpochMs(std::numeric_limits<qint64>::max());
        QCOMPARE(qint64(a.addedEpochMs), (qint64(1) << 42) - 1);

        // "New" and Recently Added compare milliseconds: photos of one second can fall on both sides.
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("a", QDate(2026, 11, 30), 1, 5);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        constexpr qint64 kSecond = 1765000000000LL;
        const qint64 added[] = {kSecond - 1, kSecond, kSecond + 1, kSecond + 999, kSecond + 1000};
        for (int i = 0; i < rows.size(); ++i)
            QVERIFY(execSql(dbPath, "UPDATE assets SET added_epoch_ms = " + QByteArray::number(added[i]) + " WHERE asset_id = '"
                                        + rows[i].id.toUtf8() + "';"));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::PhotoRowModel model;
        chitra::SnapshotPtr snap = chitra::makeSnapshot();
        QVERIFY(db.streamGridAssets({}, -1, [&](const chitra::GridAssetRow &row) { snap->add(row); return true; }));
        snap->loaded = snap->size();
        snap->rebuildDays();
        model.resetSnapshot(snap);
        for (const qint64 cutoff : {kSecond - 1, kSecond, kSecond + 1, kSecond + 500, kSecond + 999, kSecond + 1000}) {
            model.setNewCutoffEpochMs(cutoff);
            int isNew = 0;
            for (int i = 0; i < rows.size(); ++i) {
                QCOMPARE(model.assetAt(i).value("isNew").toBool(), added[i] > cutoff);
                isNew += model.assetAt(i).value("isNew").toBool();
            }
            QCOMPARE(isNew, db.countNewSince(QString(), cutoff)); // the badges and the count agree
            chitra::CatalogFilter recent;
            recent.addedSinceMs = cutoff;
            QCOMPARE(db.countAssetsForFilter(recent), int(std::count_if(std::begin(added), std::end(added),
                                                                       [&](qint64 ms) { return ms >= cutoff; })));
        }
    }

    // #523: freeing a large library takes milliseconds, so whichever way the GUI thread lets go
    // of a snapshot, another thread frees it.
    void snapshotsAreNotFreedOnTheGuiThread() {
        static std::atomic<int> freed{0}, onGui{0};
        // The hook is read when a snapshot is freed: those of earlier tests must be gone first.
        QThreadPool::globalInstance()->waitForDone();
        freed = onGui = 0;
        chitra::setSnapshotFreedHook([] {
            onGui += QThread::currentThread() == qApp->thread();
            ++freed;
        });
        const auto unhook = qScopeGuard([] { chitra::setSnapshotFreedHook(nullptr); });
        const auto snapshot = [](int photos) {
            chitra::SnapshotPtr snap = chitra::makeSnapshot();
            for (int i = 0; i < photos; ++i) {
                chitra::LightAsset a = lightAsset(QString("p%1").arg(i), 20261209 - i, 1765000000000LL - i * 86400000LL);
                snap->add(a);
            }
            snap->loaded = snap->size();
            snap->rebuildDays();
            return snap;
        };
        {
            chitra::PhotoRowModel model;
            model.resetSnapshot(snapshot(5));
            model.resetSnapshot(snapshot(4)); // another view
            QTRY_COMPARE(freed.load(), 1);
            const auto update = [&](int photos) {
                chitra::SnapshotPtr next = snapshot(photos);
                const auto runs = chitra::dayRuns(model.snapshot()->days, next->days,
                                                  chitra::changedDays(*model.snapshot(), *next));
                model.applyUpdate(std::move(next), runs);
            };
            update(6); // a sync, in days
            QTRY_COMPARE(freed.load(), 2);
            model.setDenseMode(true);
            update(7); // and in All Photos
            QTRY_COMPARE(freed.load(), 3);
            model.adoptEquivalentSnapshot(snapshot(7));
            QTRY_COMPARE(freed.load(), 4);
        }
        QTRY_COMPARE(freed.load(), 5); // the model itself is gone

        // A loader's snapshot nobody wants any more.
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("a", QDate(2026, 11, 30), 50, 60))); // a first part and a chunk
        chitra::CatalogLoader loader(dbPath);
        int parts = 0;
        loader.setHandler([&](chitra::CatalogLoader::Message &&m) { parts += m.snapshot != nullptr; });
        loader.startFullLoad(1, {}, 0, 0);
        QTRY_COMPARE(parts, 2);
        // Those two, and the chunk the loader had begun.
        QTRY_COMPARE(freed.load(), 8);
        QCOMPARE(onGui.load(), 0);
    }

    // #523: an edited photo, an original and a Shared Album's photo are cached under checksums
    // that the viewer, export and drag-out get from the grid's snapshot.
    void singlePhotoActionsGetChecksumsFromTheGrid() {
        using chitra::CacheTier;
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("cache")) && QDir().mkpath(dir.filePath("out")));
        const auto jpeg = [](QRgb color, const QSize &size) {
            QImage img(size, QImage::Format_RGB32);
            img.fill(color);
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            img.save(&buffer, "JPG");
            return bytes;
        };
        const QByteArray edit = jpeg(0xffd02040, {60, 40}), camera = jpeg(0xff2040d0, {90, 30}),
                         shared = jpeg(0xff20d040, {50, 70});
        const QString dbPath = dir.filePath("data/catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            const auto photo = [](const char *source, const char *id, const char *name, const char *original) {
                chitra::LightAsset a = lightAsset(id, 20261209, 1765000000000LL);
                a.sourceId = source;
                a.filename = name;
                a.originalChecksum = original;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {photo("icloud", "edited", "IMG_E.JPG", "orig_e")}));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {photo("icloud_shared", "theirs", "IMG_S.JPG", "orig_s")}));
            QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_cs' WHERE asset_id = 'edited';"
                                    "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES ('icloud_shared', 'S', '', 'shared', 'S');"
                                    "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud_shared', 'S', 'theirs');"));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("edit_cs", CacheTier::Display, "jpg", edit).isEmpty());
            QVERIFY(!cache.storeBytes("orig_e", CacheTier::Original, "JPG", camera).isEmpty());
            QVERIFY(!cache.storeBytes("orig_s", CacheTier::Original, "JPG", shared).isEmpty());
        }
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QList<QList<QUrl>> dragged;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &) { dragged.push_back(urls); });
        const auto check = [&](const QString &key, const QSize &shown, const QString &name, const QByteArray &exported,
                               const QString &dragName, const QByteArray &drag) {
            QTRY_COMPARE(backend.rowModel()->compositeKeyAt(0), key);
            backend.openViewer(0);
            QTRY_COMPARE(QSize(backend.viewerContentWidth(), backend.viewerContentHeight()), shown);
            QTRY_COMPARE(backend.info()->details().value("key").toString(), key);
            backend.closeViewer();
            picker.nextSavePath = dir.filePath("out/" + name);
            backend.setFocusedIndex(0);
            backend.exportCurrentOrSelected();
            QTRY_COMPARE(readFile(dir.filePath("out/" + name)), exported);
            const int before = dragged.size();
            backend.beginDragOut(0);
            QTRY_COMPARE(dragged.size(), before + 1);
            const QString path = dragged.last().value(0).toLocalFile();
            QCOMPARE(QFileInfo(path).fileName(), dragName);
            QCOMPARE(readFile(path), drag);
        };
        check("icloud|edited", QSize(60, 40), "IMG_E.JPG", camera, "IMG_E.jpg", edit);
        backend.openAlbum("icloud_shared", "S");
        check("icloud_shared|theirs", QSize(50, 70), "IMG_S.JPG", shared, "IMG_S.JPG", shared);
    }

    // F0.8 end to end: catalog_batch from a (mock) sidecar updates the grid in place while
    // the selection, focus and viewer stay on their photos.
    void backendAppliesCatalogBatchesIncrementally() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        const QVector<SyncRow> seed = syncRows("a", QDate(2026, 11, 30), 100, 25); // 2,500 photos
        QVERIFY(seedICloudCatalog(dbPath, seed));

        const QString launcher = writeBatchSidecar(dir, dbPath);
        QVERIFY(!launcher.isEmpty());

        chitra::Backend::Options opts = backendOptions(dir);
        opts.syncExecutable = launcher;
        opts.autoStartICloud = true;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        // Counts and rows are final before the window could exist; photos fill in behind.
        QCOMPARE(backend.totalCount(), 2500);
        QCOMPARE(backend.allCount(), 2500);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 2500);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_COMPARE(backend.syncPhase(), QString("idle"));

        chitra::PhotoRowModel *model = backend.rowModel();
        model->setColumns(5);
        QAbstractItemModelTester tester(model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        QSignalSpy resets(model, &QAbstractItemModel::modelReset);
        QSignalSpy inserted(model, &QAbstractItemModel::rowsInserted);

        backend.openViewer(40); // also focuses 40
        backend.toggleSelected(30);
        backend.toggleSelected(31);
        backend.setFocusedIndex(31);
        const QString selectedA = model->compositeKeyAt(30);
        const QString selectedB = model->compositeKeyAt(31);
        const QString viewerKey = model->compositeKeyAt(40);

        // Batch 1: three photos from today (a new top day) and a crawl page of older days.
        QVector<SyncRow> batch = syncRows("today", QDate(2026, 12, 8), 1, 3);
        batch += syncRows("old", QDate(2026, 6, 1), 4, 10);
        QVERIFY(write(dir.filePath("batch-1.sql"), syncUpsertSql(batch)));
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 2543);
        QTRY_COMPARE(backend.syncPhase(), QString("idle"));
        QCOMPARE(resets.count(), 0);
        QVERIFY(!inserted.isEmpty());
        QCOMPARE(inserted.first().at(1).toInt(), 0); // the new day went in at the top
        QVERIFY(backend.isSelected(33) && backend.isSelected(34));
        QCOMPARE(model->compositeKeyAt(33), selectedA);
        QCOMPARE(backend.focusedIndex(), 34);
        QVERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerIndex(), 43);
        QCOMPARE(model->compositeKeyAt(43), viewerKey);

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        QCOMPARE(modelRows(*model), referenceRows(db.loadLightAssets(), 5));

        // Batch 2: a favorite set on the phone. An update keeps its rowid and the count, so
        // only the verify pass when the sync goes idle can show it.
        SyncRow fav = seed.at(0);
        fav.favorite = true;
        QVERIFY(write(dir.filePath("batch-2.sql"), syncUpsertSql({fav})));
        backend.refreshNow();
        QTRY_COMPARE(backend.favoritesCount(), 1);
        const int favIndex = model->indexForKey("icloud|" + fav.id);
        QTRY_VERIFY(model->assetAt(favIndex).value("isFavorite").toBool());
        QCOMPARE(modelRows(*model), referenceRows(db.loadLightAssets(), 5));

        // Batch 3: a selected photo deleted on the phone (a tombstone): it leaves the grid
        // and the selection.
        SyncRow gone = seed.at(30);
        gone.deleted = true;
        QVERIFY(write(dir.filePath("batch-3.sql"), syncUpsertSql({gone})));
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 2542);
        QCOMPARE(resets.count(), 0);
        QCOMPARE(backend.selectedCount(), 1);
        QVERIFY(backend.isSelected(model->indexForKey(selectedB)));
        QCOMPARE(model->compositeKeyAt(backend.viewerIndex()), viewerKey);
        QCOMPARE(modelRows(*model), referenceRows(db.loadLightAssets(), 5));

        // Batch 4: a video's runtime changes in place (trimmed in Photos). Like a
        // favorite it keeps the rowid, so the idle verify pass must pick it up.
        const QByteArray vid = ("icloud|" + seed.at(60).id).toUtf8();
        QVERIFY(execSql(dbPath, "UPDATE masters SET item_type = 'video' WHERE master_id = 'm-" + seed.at(60).id.toUtf8() + "';"));
        backend.refreshNow();
        QTRY_VERIFY(model->assetAt(model->indexForKey(QString::fromUtf8(vid))).value("isVideo").toBool());
        QCOMPARE(model->assetAt(model->indexForKey(QString::fromUtf8(vid))).value("durationText").toString(), QString());
        QVERIFY(write(dir.filePath("batch-4.sql"),
                      "UPDATE assets SET duration_ms = 83400 WHERE asset_id = '" + seed.at(60).id.toUtf8() + "';"));
        QSignalSpy tilesChanged(model, &QAbstractItemModel::dataChanged);
        backend.refreshNow();
        QTRY_COMPARE(model->assetAt(model->indexForKey(QString::fromUtf8(vid))).value("durationText").toString(),
                     QString("1:23"));
        // The visible delegates only re-read their tiles on dataChanged for the video's row.
        const int vidRow = model->rowForAssetIndex(model->indexForKey(QString::fromUtf8(vid)));
        QTRY_VERIFY(std::any_of(tilesChanged.cbegin(), tilesChanged.cend(), [vidRow](const QList<QVariant> &args) {
            return args.at(0).toModelIndex().row() <= vidRow && args.at(1).toModelIndex().row() >= vidRow;
        }));
        QCOMPARE(resets.count(), 0);
        QCOMPARE(model->compositeKeyAt(backend.viewerIndex()), viewerKey);
    }

    // The media types backfill reports its changes after the sync went idle: the sidebar count
    // and an open media type view follow them, though the rows keep their rowids.
    void mediaTypesStoredAfterTheSyncWentIdleShowUp() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("a", QDate(2026, 11, 30), 10, 25))); // past the unthrottled 200
        QVERIFY(execSql(dbPath, "UPDATE assets SET media_kinds = 128 WHERE rowid <= 220;"));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.syncExecutable = writeBatchSidecar(dir, dbPath, true);
        QVERIFY(!opts.syncExecutable.isEmpty());
        opts.autoStartICloud = true;
        chitra::Backend backend(opts);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.setView("screenshots");
        QTRY_COMPARE(backend.totalCount(), 220);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 220);
        const auto screenshots = [&] { return backend.mediaKindCounts().at(7).toInt(); };
        QCOMPARE(screenshots(), 220);

        QVERIFY(write(dir.filePath("batch-1.sql"), "UPDATE assets SET media_kinds = 128 WHERE rowid <= 225;"));
        backend.refreshNow();
        QTRY_COMPARE(screenshots(), 225);
        QTRY_COMPARE(backend.totalCount(), 225);
        QCOMPARE(backend.syncPhase(), QString("idle"));
        QVERIFY(!backend.syncBusy());

        // One photo leaves the view and another joins it: the count stays, so only the idle that
        // ends the backfill (here the next request's) can show it. The panorama tells when the
        // batch itself has been read.
        const auto shown = [&] {
            QSet<QString> ids;
            for (int i = 0; i < backend.totalCount(); ++i)
                ids.insert(backend.rowModel()->assetAt(i).value("assetId").toString());
            return ids;
        };
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        const auto stored = [&] {
            chitra::CatalogFilter filter;
            filter.mediaKinds = 128;
            QSet<QString> ids;
            db.streamGridAssets(filter, -1, [&](const chitra::GridAssetRow &row) {
                ids.insert(QString::fromUtf8(row.assetId));
                return true;
            });
            return ids;
        };
        const QSet<QString> before = stored();
        QCOMPARE(shown(), before);
        QVERIFY(write(dir.filePath("batch-2.sql"), "UPDATE assets SET media_kinds = 0 WHERE rowid = 3;"
                                                   "UPDATE assets SET media_kinds = 128 WHERE rowid = 230;"
                                                   "UPDATE assets SET media_kinds = 8 WHERE rowid = 240;"));
        backend.refreshNow();
        QTRY_COMPARE(backend.mediaKindCounts().at(3).toInt(), 1);
        QCOMPARE(screenshots(), 225);
        const QSet<QString> after = stored();
        QVERIFY(after != before);
        backend.refreshNow();
        QTRY_COMPARE(shown() - after, QSet<QString>());
        QCOMPARE(shown(), after);
    }

    // #483: the passes after a sync are told apart from it: how far they are, that the library isn't
    // syncing, and nothing of the catalog is read again for them until they report changes.
    void passesAfterASyncAreNoSync() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("a", QDate(2026, 11, 30), 3, 2)));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.syncExecutable = dir.filePath("fake-sync");
        opts.autoStartICloud = true;
        // Runs steps-N.json at the Nth sync_start: events, and SQL that no event reports.
        QVERIFY(write(opts.syncExecutable, "#!/usr/bin/env python3\n"
            "import json, sqlite3, sys\n"
            "from pathlib import Path\n"
            "n = 0\n"
            "for line in sys.stdin:\n"
            "    cmd = json.loads(line).get('cmd')\n"
            "    if cmd == 'auth_resume':\n"
            "        print(json.dumps({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com'}), flush=True)\n"
            "    elif cmd == 'sync_start':\n"
            "        n += 1\n"
            "        steps = Path(sys.argv[0]).with_name('steps-%d.json' % n)\n"
            "        for step in json.loads(steps.read_text()) if steps.exists() else []:\n"
            "            if 'sql' in step:\n"
            "                db = sqlite3.connect('" + dbPath.toUtf8() + "', timeout=30)\n"
            "                db.executescript(step['sql'])\n"
            "                db.close()\n"
            "            elif 'exit' in step: sys.exit(1)\n"
            "            else: print(json.dumps(step), flush=True)\n"
            "    elif cmd == 'shutdown': break\n"));
        QVERIFY(QFile::setPermissions(opts.syncExecutable, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto phase = [](const char *name) { return QJsonObject{{"event", "sync_progress"}, {"phase", name}, {"synced", 0}, {"total", 0}}; };
        const auto pass = [](const char *name, int done, int total) {
            return QJsonObject{{"event", "background_progress"}, {"phase", name}, {"done", done}, {"total", total}};
        };
        const auto newPhoto = [](const char *id, int day) {
            return QJsonObject{{"sql", QString::fromUtf8(syncUpsertSql(syncRows(id, QDate(2026, 12, day), 1, 1)))}};
        };
        const auto steps = [&](int n, const QJsonArray &list) {
            return write(dir.filePath(QStringLiteral("steps-%1.json").arg(n)), QJsonDocument(list).toJson());
        };
        QVERIFY(steps(1, {newPhoto("b", 1), phase("changes"), phase("idle")}));
        QVERIFY(steps(2, {newPhoto("c", 2), pass("media_types", 0, 60'000), phase("idle"), pass("media_types", 25, 60'000),
                          pass("details", 3'000, 60'000), pass("people", 0, 0), phase("idle"), pass("", 0, 0)}));
        QVERIFY(steps(3, {newPhoto("d", 3), phase("changes"), phase("idle")}));
        QVERIFY(steps(4, {pass("details", 3'025, 60'000), QJsonObject{{"exit", 1}}}));

        chitra::Backend backend(opts);
        QStringList told;
        bool busy = false;
        connect(&backend, &chitra::Backend::backgroundChanged, this, [&] {
            told << QStringLiteral("%1 %2 %3").arg(backend.backgroundPhase()).arg(backend.backgroundDone()).arg(backend.backgroundTotal());
            busy |= backend.syncBusy();
        });
        QTRY_COMPARE(backend.totalCount(), 7); // signing in starts the first sync
        QCOMPARE(told, QStringList());
        QVector<int> counts; // each one the user got to see
        connect(&backend, &chitra::Backend::catalogUpdated, this, [&] {
            if (counts.isEmpty() || counts.last() != backend.totalCount())
                counts << backend.totalCount();
        });

        backend.refreshNow();
        QTRY_COMPARE(told, (QStringList{"media_types 0 60000", "media_types 25 60000", "details 3000 60000", "people 0 0", " 0 0"}));
        QVERIFY(!busy);
        QCOMPARE(backend.syncPhase(), QString("idle"));
        // Had any of that read the catalog, it would have found the eighth photo before the ninth was there.
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 9);
        counts.removeAll(7);
        QCOMPARE(counts, QVector<int>{9});

        told.clear();
        backend.refreshNow();
        QTRY_COMPARE(told, (QStringList{"details 3025 60000", " 0 0"})); // gone with the sidecar
        QVERIFY(!busy);
    }

    // Video runtimes go from assets.duration_ms to the tile badge text, for videos only.
    void videoRuntimeReachesGridTiles() {
        QCOMPARE(chitra::durationSecFromMs(0), quint16(0));
        QCOMPARE(chitra::durationSecFromMs(-5), quint16(0));
        QCOMPARE(chitra::durationSecFromMs(300), quint16(1)); // a real clip never shows "0:00"
        QCOMPARE(chitra::durationSecFromMs(7499), quint16(7));
        QCOMPARE(chitra::durationSecFromMs(7500), quint16(8));
        QCOMPARE(chitra::durationSecFromMs(48LL * 3600 * 1000), quint16(0xFFFF));
        QCOMPARE(chitra::videoDurationText(0), QString());
        QCOMPARE(chitra::videoDurationText(8), QString("0:08"));
        QCOMPARE(chitra::videoDurationText(754), QString("12:34"));
        QCOMPARE(chitra::videoDurationText(3600), QString("1:00:00"));
        QCOMPARE(chitra::videoDurationText(3725), QString("1:02:05"));

        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        const QVector<SyncRow> seed = syncRows("v", QDate(2026, 11, 30), 1, 6);
        QVERIFY(seedICloudCatalog(dbPath, seed));
        const QHash<QString, QPair<QByteArray, qint64>> setup{
            {seed.at(0).id, {"video", 7600}},    // -> 0:08
            {seed.at(1).id, {"video", 3725000}}, // -> 1:02:05
            {seed.at(2).id, {"video", 0}},       // unknown: the badge says VIDEO
            {seed.at(3).id, {"image", 5000}},    // a stray runtime on a photo is ignored
        };
        QByteArray sql;
        for (auto it = setup.cbegin(); it != setup.cend(); ++it) {
            const QByteArray id = it.key().toUtf8();
            sql += "UPDATE masters SET item_type = '" + it.value().first + "' WHERE master_id = 'm-" + id + "';\n";
            sql += "UPDATE assets SET duration_ms = " + QByteArray::number(it.value().second) + " WHERE asset_id = '" + id + "';\n";
        }
        QVERIFY(execSql(dbPath, sql));

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        const auto got = db.getAsset("icloud", seed.at(1).id);
        QVERIFY(got.has_value());
        QCOMPARE(got->durationSec, quint16(3725));
        db.close();

        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 6);
        chitra::PhotoRowModel *model = backend.rowModel();
        auto tile = [model](const QString &id) { return model->assetAt(model->indexForKey("icloud|" + id)); };
        QCOMPARE(tile(seed.at(0).id).value("durationText").toString(), QString("0:08"));
        QCOMPARE(tile(seed.at(1).id).value("durationText").toString(), QString("1:02:05"));
        QVERIFY(tile(seed.at(2).id).value("isVideo").toBool());
        QCOMPARE(tile(seed.at(2).id).value("durationText").toString(), QString());
        QVERIFY(!tile(seed.at(3).id).value("isVideo").toBool());
        QCOMPARE(tile(seed.at(3).id).value("durationText").toString(), QString());
        QCOMPARE(tile(seed.at(4).id).value("durationText").toString(), QString());
    }

    void exifReaderReadsCameraAndExposureInBothByteOrders() {
        for (const bool le : {true, false}) {
            const chitra::ExifInfo e = chitra::ExifReader::parseJpeg(jpegWithApp1(tinyJpeg(), iphoneExifTiff(le)));
            QCOMPARE(e.cameraName(), QString("Apple iPhone 16 Pro"));
            QCOMPARE(e.lensName(), QString("Back triple camera 6.765mm f/1.78"));
            QCOMPARE(e.apertureText(), QString("ƒ1.78"));
            QCOMPARE(e.shutterText(), QString("1/120 s"));
            QCOMPARE(e.isoText(), QString("ISO 80"));
            QCOMPARE(e.focalText(), QString("24 mm"));
            QCOMPARE(e.exposureBiasText(), QString("−0.3 ev"));
        }
        // A camera whose model doesn't repeat the maker, a long exposure, no bias.
        TiffWriter w{true};
        const chitra::ExifInfo fuji = chitra::ExifReader::parseJpeg(jpegWithApp1(tinyJpeg(),
            w.build({w.ascii(0x010F, "FUJIFILM"), w.ascii(0x0110, "X100V")},
                    {w.rational(0x829A, 2, 1), w.rational(0x920A, 23, 1)})));
        QCOMPARE(fuji.cameraName(), QString("FUJIFILM X100V"));
        QCOMPARE(fuji.shutterText(), QString("2 s"));
        QCOMPARE(fuji.focalText(), QString("23 mm"));
        QVERIFY(fuji.exposureBiasText().isEmpty());
        QVERIFY(fuji.apertureText().isEmpty());
        // An iPhone model already names its maker in some exports ("Apple iPhone 8").
        const chitra::ExifInfo apple = chitra::ExifReader::parseJpeg(jpegWithApp1(tinyJpeg(),
            w.build({w.ascii(0x010F, "Apple"), w.ascii(0x0110, "Apple iPhone 8")}, {})));
        QCOMPARE(apple.cameraName(), QString("Apple iPhone 8"));
    }

    void exifReaderSurvivesCorruptAndMissingData() {
        const QByteArray good = jpegWithApp1(tinyJpeg(), iphoneExifTiff(true));
        QVERIFY(chitra::ExifReader::parseJpeg(tinyJpeg()).isEmpty());               // no APP1
        QVERIFY(chitra::ExifReader::parseJpeg(QByteArray("not a jpeg")).isEmpty());
        QVERIFY(chitra::ExifReader::parseJpeg(QByteArray()).isEmpty());
        QVERIFY(chitra::ExifReader::readFile(QString()).isEmpty());
        QVERIFY(chitra::ExifReader::readFile("/nonexistent/thumb.jpg").isEmpty());
        // Every truncation, and garbage over the TIFF block, must neither crash nor read out of bounds.
        for (int n = 0; n < 220 && n < good.size(); ++n)
            chitra::ExifReader::parseJpeg(good.left(n));
        for (int at = 12; at < 200; at += 3) {
            QByteArray bad = good;
            for (int k = 0; k < 4 && at + k < bad.size(); ++k)
                bad[at + k] = char(0xff);
            chitra::ExifReader::parseJpeg(bad);
        }
    }

    void infoPanelDescribesViewerPhotosWithoutWaitingOnSteps() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("info", QDate(2025, 3, 15), 1, 4);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const QByteArray a0 = rows[0].id.toUtf8(), a1 = rows[1].id.toUtf8(), a2 = rows[2].id.toUtf8();
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET latitude = 38.7139, longitude = -9.1334 WHERE asset_id = '" + a0 + "';"
            "UPDATE assets SET latitude = 0, longitude = 0, zone_name = 'SharedSync-1' WHERE asset_id = '" + a1 + "';"
            "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'al1', 'album', 'Lisbon 2025'),"
            " ('icloud', 'al2', 'folder', 'Trips'), ('icloud', 'al3', 'album', 'Gone');"
            "UPDATE albums SET is_deleted = 1 WHERE album_id = 'al3';"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'al1', '" + a0 + "'),"
            " ('icloud', 'al2', '" + a0 + "'), ('icloud', 'al3', '" + a0 + "');"));
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, opts.cacheDir);
            // Photo 0 and 2 have Apple's EXIF in the thumbnail; photo 1 has a plain JPEG.
            QVERIFY(!cache.storeBytes("t-" + rows[0].id, chitra::CacheTier::Thumb, "jpg",
                                      jpegWithApp1(tinyJpeg(), iphoneExifTiff(true))).isEmpty());
            QVERIFY(!cache.storeBytes("t-" + rows[1].id, chitra::CacheTier::Thumb, "jpg", tinyJpeg()).isEmpty());
            QVERIFY(!cache.storeBytes("t-" + rows[2].id, chitra::CacheTier::Thumb, "jpg",
                                      jpegWithApp1(tinyJpeg(), iphoneExifTiff(false))).isEmpty());
        }

        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        std::unique_ptr<chitra::MapTileProvider> tiles(backend.createMapTileProvider());
        auto detach = qScopeGuard([&backend] { backend.detachMapTileProvider(); });
        QTRY_COMPARE(backend.totalCount(), 4);
        chitra::InfoPanel *info = backend.info();
        QVERIFY(!info->isOpen());
        // Grid with the drawer closed: nothing to describe, nothing read.
        backend.setFocusedIndex(0);
        QVERIFY(info->details().isEmpty());

        // The viewer header needs when and where even with the drawer closed.
        backend.openViewer(0);
        QVariantMap d = info->details();
        QCOMPARE(d.value("key").toString(), "icloud|" + rows[0].id);
        QCOMPARE(d.value("filename").toString(), rows[0].id + ".HEIC");
        QCOMPARE(d.value("formatText").toString(), QString("HEIC"));
        QVERIFY(!d.value("dateText").toString().isEmpty());
        QCOMPARE(d.value("offsetText").toString(), QString("GMT"));
        QCOMPARE(d.value("library").toString(), QString("personal"));
        QTRY_VERIFY(info->details().value("ready").toBool());
        d = info->details();
        QCOMPARE(d.value("place").toString(), QString("Lisbon"));
        QCOMPARE(d.value("gpsText").toString(), QString("38.7139° N, 9.1334° W"));
        QCOMPARE(d.value("albums").toString(), QString("Lisbon 2025")); // not the folder, not the deleted album
        QCOMPARE(d.value("camera").toString(), QString("Apple iPhone 16 Pro"));
        QCOMPARE(d.value("shutter").toString(), QString("1/120 s"));

        // Stepping lands on read-ahead details in the same call: no frame without them.
        QTRY_VERIFY(info->isCached("icloud|" + rows[1].id));
        backend.stepViewer(1);
        d = info->details();
        QCOMPARE(d.value("key").toString(), "icloud|" + rows[1].id);
        QVERIFY(d.value("ready").toBool());
        QCOMPARE(d.value("library").toString(), QString("shared"));
        QVERIFY(!d.contains("latitude")); // 0,0 is "no location", not the Gulf of Guinea
        QVERIFY(!d.contains("place"));
        QVERIFY(!d.contains("camera")); // a thumbnail without EXIF hides the section
        QTRY_VERIFY(info->isCached("icloud|" + rows[2].id));
        backend.stepViewer(1);
        QCOMPARE(info->details().value("iso").toString(), QString("ISO 80")); // big-endian EXIF

        // Photo 3's thumbnail isn't on disk yet: no camera, until it arrives.
        QTRY_VERIFY(info->isCached("icloud|" + rows[3].id));
        backend.stepViewer(1);
        QVERIFY(info->details().value("ready").toBool());
        QVERIFY(!info->details().contains("camera"));
        QVERIFY(!backend.cacheManager()->storeBytes("t-" + rows[3].id, chitra::CacheTier::Thumb, "jpg",
                                                    jpegWithApp1(tinyJpeg(), iphoneExifTiff(true))).isEmpty());
        emit backend.assetThumbReady("icloud|" + rows[3].id);
        QTRY_COMPARE(info->details().value("camera").toString(), QString("Apple iPhone 16 Pro"));

        // Closing the viewer with the drawer closed stops describing anything.
        backend.closeViewer();
        QVERIFY(info->details().isEmpty());
    }

    void infoPanelFollowsGridFocusAndSummarisesSelection() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVector<SyncRow> rows = syncRows("sel", QDate(2025, 3, 16), 2, 3);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 38.7139, longitude = -9.1334;"
                                "UPDATE masters SET item_type = 'video' WHERE master_id = 'm-" + rows[1].id.toUtf8() + "';"));

        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        std::unique_ptr<chitra::MapTileProvider> tiles(backend.createMapTileProvider());
        auto detach = qScopeGuard([&backend] { backend.detachMapTileProvider(); });
        QTRY_COMPARE(backend.totalCount(), 6);
        chitra::InfoPanel *info = backend.info();

        backend.setFocusedIndex(2);
        QVERIFY(info->details().isEmpty());
        info->toggle();
        QVERIFY(info->isOpen());
        QCOMPARE(info->details().value("key").toString(), "icloud|" + rows[2].id);
        backend.moveFocus(1);
        QCOMPARE(info->details().value("key").toString(), "icloud|" + rows[3].id);

        // Three selected (one video) across both days.
        backend.toggleSelected(0);
        backend.toggleSelected(1);
        backend.toggleSelected(4);
        QTRY_VERIFY(info->details().value("multi").toBool());
        QTRY_VERIFY(info->details().value("ready").toBool());
        const QVariantMap d = info->details();
        QCOMPARE(d.value("count").toInt(), 3);
        QCOMPARE(d.value("photos").toInt(), 2);
        QCOMPARE(d.value("videos").toInt(), 1);
        QVERIFY(d.value("dateRange").toString().contains(QStringLiteral(" – ")));
        QCOMPARE(d.value("places").toString(), QString("Lisbon"));

        backend.clearSelection();
        QTRY_VERIFY(!info->details().value("multi").toBool());
        QCOMPARE(info->details().value("key").toString(), "icloud|" + rows[3].id);

        // Select All (Ctrl+A) is summarised like any selection, and so is one photo taken out of it.
        backend.selectAll();
        QTRY_COMPARE(info->details().value("count").toInt(), 6);
        QTRY_VERIFY(info->details().value("ready").toBool());
        QCOMPARE(info->details().value("videos").toInt(), 1);
        QCOMPARE(info->details().value("places").toString(), QString("Lisbon"));
        backend.toggleSelected(1);
        QTRY_COMPARE(info->details().value("count").toInt(), 5);
        QCOMPARE(info->details().value("videos").toInt(), 0);
        backend.clearSelection();
        QTRY_VERIFY(!info->details().value("multi").toBool());

        // Places has no drawer.
        backend.openMap();
        QVERIFY(info->details().isEmpty());
    }

    // Ctrl+A selects the whole view without a key per photo: deselecting, re-selecting a
    // range and clearing work against it, and nothing is selected outside the view.
    void selectAllCoversTheViewAndTakesPhotosOut() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("all", QDate(2025, 3, 16), 4, 5);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 20);
        QSignalSpy changed(&backend, &chitra::Backend::selectionChanged);

        backend.selectAll();
        QCOMPARE(changed.count(), 1);
        QCOMPARE(backend.selectedCount(), 20);
        for (int i = 0; i < 20; ++i)
            QVERIFY(backend.isSelected(i));
        QVERIFY(!backend.isSelected(20));
        backend.selectAll(); // already everything: no change to announce
        QCOMPARE(changed.count(), 1);

        backend.setFocusedIndex(7);
        backend.toggleSelected(7);
        QCOMPARE(backend.selectedCount(), 19);
        QVERIFY(!backend.isSelected(7));
        QVERIFY(backend.isSelected(6) && backend.isSelected(8));
        backend.toggleSelected(9);
        QCOMPARE(backend.selectedCount(), 18);
        backend.selectRangeTo(6); // from 9, the last one clicked: 7 and 9 come back
        QCOMPARE(backend.selectedCount(), 20);
        QVERIFY(backend.isSelected(7) && backend.isSelected(9));

        // Export of the selection asks for a folder, as for any batch.
        backend.toggleSelected(0);
        backend.exportCurrentOrSelected();
        QCOMPARE(picker.directoryRequests, 1);

        backend.clearSelection();
        QCOMPARE(backend.selectedCount(), 0);
        for (int i = 0; i < 20; ++i)
            QVERIFY(!backend.isSelected(i));
        backend.selectAll();
        backend.setView("favorites"); // another view starts with nothing selected
        QCOMPARE(backend.selectedCount(), 0);
    }

    // #22: switching library keeps the view and the date, clears the selection, closes the
    // viewer, and takes every count and My Albums with it; the choice survives a restart.
    void librarySwitcherKeepsDateAndFollowsEveryView() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        // Three photos a day for 400 days: -000 and -002 personal, -001 shared. Favorites every
        // tenth day. The newest day is personal only, so the libraries' newest photos differ.
        QVector<SyncRow> seed = syncRows("p", QDate(2026, 11, 30), 400, 3);
        for (SyncRow &r : seed)
            r.favorite = r.id.mid(2, 4).toInt() % 10 == 0;
        seed << syncRows("p-new", QDate(2026, 12, 1), 1, 1);
        QVERIFY(seedICloudCatalog(dbPath, seed));
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 'p-%-001';"
            "UPDATE assets SET latitude = 10, longitude = 20 WHERE asset_id LIKE 'p-0000-%';"
            "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES "
            "  ('icloud', 'A', 'PrimarySync', 'album', 'Trip'), ('icloud', 'P', 'PrimarySync', 'album', 'Mine');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A', 'p-0000-000'), "
            "  ('icloud', 'A', 'p-0000-001'), ('icloud', 'A', 'p-0000-002'), ('icloud', 'P', 'p-0000-000');"));
        const auto loaded = [](chitra::Backend &b) {
            return !b.viewLoading() && b.rowModel()->loadedCount() == b.totalCount();
        };
        const auto albumCount = [](chitra::Backend &b, const QString &id) {
            for (const QVariant &a : b.userAlbums()) {
                if (a.toMap().value("albumId").toString() == id)
                    return a.toMap().value("itemCount").toInt();
            }
            return -1;
        };
        {
            chitra::Backend backend(opts);
            QTRY_VERIFY(loaded(backend));
            chitra::PhotoRowModel *model = backend.rowModel();
            QVERIFY(backend.hasSharedLibrary());
            QCOMPARE(backend.library(), QString("both"));
            QCOMPARE(backend.totalCount(), 1201);
            QTRY_COMPARE(albumCount(backend, "A"), 3);

            // At the newest photos it stays at the newest.
            QSignalSpy toRow(&backend, &chitra::Backend::scrollToRowRequested);
            QSignalSpy toPlace(&backend, &chitra::Backend::navigationPositionRequested);
            backend.setLibrary("shared");
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 400);
            QCOMPARE(toPlace.count(), 0);
            QCOMPARE(toRow.last().at(0).toInt(), 0);
            for (int i = 0; i < backend.totalCount(); ++i)
                QVERIFY(model->assetAt(i).value("isShared").toBool());
            QCOMPARE(backend.allCount(), 400);
            QCOMPARE(backend.favoritesCount(), 40);
            QCOMPARE(backend.geoCount(), 1);
            QCOMPARE(backend.wholeLibraryCount(), 1201); // the disk projection covers everything
            QCOMPARE(backend.sources().first().toMap().value("itemCount").toInt(), 400);
            QTRY_COMPARE(albumCount(backend, "A"), 1);
            QCOMPARE(albumCount(backend, "P"), 0);

            // Scrolled to a day, with its photo focused: the other library opens at that day.
            const int at = model->indexForKey("icloud|p-0200-001");
            QVERIFY(at > 0);
            const int day = model->localDayAt(at);
            backend.setFocusedIndex(at);
            backend.noteViewportTop(model->rowForAssetIndex(at), day / 10000, day / 100 % 100);
            backend.toggleSelected(at);
            QCOMPARE(backend.selectedCount(), 1);
            const int steps = backend.navHistory().size();
            backend.setLibrary("personal");
            QCOMPARE(backend.selectedCount(), 0);
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 801);
            QTRY_COMPARE(toPlace.count(), 1);
            QCOMPARE(model->rowAt(toPlace.last().at(0).toInt()).localDay, day);
            QTRY_COMPARE(model->localDayAt(backend.focusedIndex()), day);
            QCOMPARE(backend.navHistory().size(), steps); // not a place to go Back to

            // An open photo both libraries show: the viewer closes, the grid lands on it.
            const int open = model->indexForKey("icloud|p-0300-002");
            backend.openViewer(open);
            QVERIFY(backend.viewerOpen());
            backend.cycleLibrary(false); // personal, then shared
            QVERIFY(!backend.viewerOpen());
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 400);
            QTRY_COMPARE(model->compositeKeyAt(backend.focusedIndex()), QString("icloud|p-0300-001")); // the same day

            // Views and albums follow it, and a switch inside one stays in it.
            backend.setView("favorites");
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 40);
            backend.openAlbum("icloud", "A");
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 1);
            QCOMPARE(model->compositeKeyAt(0), QString("icloud|p-0000-001"));
            backend.cycleLibrary(true);
            QCOMPARE(backend.library(), QString("both"));
            QCOMPARE(backend.noticeMessage(), QString("Both Libraries"));
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 3);
            QCOMPARE(backend.activeAlbumId(), QString("A"));

            // An empty album in one library has a way back.
            backend.setLibrary("shared");
            backend.openAlbum("icloud", "P");
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 0);
            backend.setLibrary("both");
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 1);

            // Places.
            backend.openMap();
            QTRY_COMPARE(backend.mapController()->totalGeoCount(), 3);
            backend.setLibrary("personal");
            QTRY_COMPARE(backend.mapController()->totalGeoCount(), 2);
            QCOMPARE(backend.activeView(), QString("map"));
            QTRY_COMPARE(backend.geoCount(), 2);
        }
        {
            chitra::Backend backend(opts); // remembered, from the first frame
            QCOMPARE(backend.library(), QString("personal"));
            QCOMPARE(backend.totalCount(), 801);
            QTRY_COMPARE(albumCount(backend, "A"), 2);
        }
    }

    // #22: without a Shared Library nothing is filtered, whatever was chosen before; the
    // choice applies again when one arrives at a sync. New photos keep to their library.
    void librarySwitcherFollowsTheSharedLibraryComingAndGoing() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("p", QDate(2026, 11, 30), 5, 2)));
        {
            QSettings settings(QDir(opts.dataDir).filePath("settings.ini"), QSettings::IniFormat);
            settings.setValue("ui/library", "shared");
        }
        const QByteArray join = syncUpsertSql(syncRows("s", QDate(2026, 11, 29), 2, 1))
            + "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 's-%';";
        QVERIFY(write(dir.filePath("batch-1.sql"), join));
        opts.autoStartICloud = true;
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        QVERIFY(!opts.syncExecutable.isEmpty());

        chitra::Backend backend(opts);
        const auto ids = [&] {
            QStringList out;
            for (int i = 0; i < backend.totalCount(); ++i)
                out << backend.rowModel()->assetAt(i).value("assetId").toString();
            return out;
        };
        QCOMPARE(backend.totalCount(), 10);
        QVERIFY(!backend.hasSharedLibrary());
        QCOMPARE(backend.library(), QString("both"));
        backend.setLibrary("personal"); // nothing to choose between
        backend.cycleLibrary(true);
        QCOMPARE(backend.library(), QString("both"));
        QVERIFY(backend.noticeMessage().isEmpty());

        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_VERIFY(backend.hasSharedLibrary());
        QCOMPARE(backend.library(), QString("shared"));
        QTRY_COMPARE(ids(), QStringList({"s-0000-000", "s-0001-000"}));
        QTRY_VERIFY(!backend.syncBusy());
        // Write batches atomically (tmp + rename) so the mock sidecar never reads a half-written file.
        const auto writeBatch = [&](const QString &name, const QByteArray &sql) {
            const QString tmp = dir.filePath(name + ".tmp");
            return write(tmp, sql) && QFile::rename(tmp, dir.filePath(name));
        };
        QVERIFY(writeBatch("batch-2.sql",
                           syncUpsertSql(syncRows("p-late", QDate(2026, 12, 2), 1, 1))
                           + syncUpsertSql(syncRows("s-late", QDate(2026, 12, 1), 1, 1))
                           + "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 's-late-%';"));
        backend.refreshNow();
        QTRY_COMPARE(ids(), QStringList({"s-late-0000-000", "s-0000-000", "s-0001-000"}));
        QTRY_VERIFY(!backend.syncBusy());
        QVERIFY(writeBatch("batch-3.sql", "UPDATE assets SET is_deleted = 1 WHERE zone_name = 'SharedSync-1';"));
        backend.refreshNow();
        QTRY_VERIFY(!backend.hasSharedLibrary());
        QCOMPARE(backend.library(), QString("both"));
        QTRY_COMPARE(backend.totalCount(), 11);
        QVERIFY(ids().contains("p-late-0000-000"));
    }

    // Select All during a startup load counts, exports and drags the photos loaded so far, and
    // the rest join as they stream in. Taking every photo out again leaves no selection behind
    // to catch the photos that load later. The rest of each load is held back until the test
    // lets it go, so what has loaded doesn't depend on thread timing.
    void selectAllFollowsAStreamedLoad() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"),
                                  syncRows("s", QDate(2026, 11, 30), 100, 25))); // 2,500 photos
        const int first = chitra::CatalogLoader::kFirstPartRows;
        {
            QSemaphore rest;
            opts.afterLoaderFirstPart = [&rest] { rest.acquire(); };
            FakeFilePicker picker;
            chitra::Backend backend(opts, &picker);
            const auto release = qScopeGuard([&rest] { rest.release(100); });
            QCOMPARE(backend.totalCount(), 2500);
            QCOMPARE(backend.rowModel()->loadedCount(), first);
            backend.selectAll();
            QCOMPARE(backend.selectedCount(), first);
            QSignalSpy changed(&backend, &chitra::Backend::selectionChanged);
            rest.release();
            QTRY_COMPARE(backend.rowModel()->loadedCount(), 2500);
            QVERIFY(changed.count() > 0); // tiles and the Info summary hear about the new photos
            QCOMPARE(backend.selectedCount(), 2500);
            QVERIFY(backend.isSelected(2499));
        }
        {
            QSemaphore rest;
            opts.afterLoaderFirstPart = [&rest] { rest.acquire(); };
            FakeFilePicker picker;
            chitra::Backend backend(opts, &picker);
            const auto release = qScopeGuard([&rest] { rest.release(100); });
            QCOMPARE(backend.rowModel()->loadedCount(), first);
            backend.selectAll();
            for (int i = 0; i < first; ++i)
                backend.toggleSelected(i);
            QCOMPARE(backend.selectedCount(), 0);
            rest.release();
            QTRY_COMPARE(backend.rowModel()->loadedCount(), 2500);
            QCOMPARE(backend.selectedCount(), 0);
            QVERIFY(!backend.isSelected(2499));
        }
    }

    // A Select All whose photos are all gone (one taken out, the other deleted on the phone)
    // is no selection: a photo that syncs in afterwards stays unselected.
    void emptiedSelectAllLeavesLaterPhotosUnselected() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        const QVector<SyncRow> seed = syncRows("r", QDate(2026, 11, 30), 1, 2);
        QVERIFY(seedICloudCatalog(dbPath, seed));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        QVERIFY(!opts.syncExecutable.isEmpty());
        opts.autoStartICloud = true;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_COMPARE(backend.syncPhase(), QString("idle"));
        chitra::PhotoRowModel *model = backend.rowModel();

        backend.selectAll();
        backend.toggleSelected(model->indexForKey("icloud|" + seed.at(0).id));
        QCOMPARE(backend.selectedCount(), 1);
        SyncRow gone = seed.at(1);
        gone.deleted = true;
        QVERIFY(write(dir.filePath("batch-1.sql"), syncUpsertSql({gone})));
        QSignalSpy changed(&backend, &chitra::Backend::selectionChanged);
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 1);
        QCOMPARE(backend.selectedCount(), 0);
        QVERIFY(changed.count() > 0); // the "1 selected" label hears that it is gone

        const QVector<SyncRow> arrived = syncRows("new", QDate(2026, 12, 8), 1, 1);
        QVERIFY(write(dir.filePath("batch-2.sql"), syncUpsertSql(arrived)));
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 2);
        QTRY_COMPARE(backend.syncPhase(), QString("idle"));
        QCOMPARE(backend.selectedCount(), 0);
        QVERIFY(!backend.isSelected(model->indexForKey("icloud|" + arrived.at(0).id)));
    }

    // #2: a drag of a large selection that would need too many downloads is refused at once.
    void dragRefusesASelectionThatNeedsTooManyDownloads() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"),
                                  syncRows("d", QDate(2025, 3, 16), 4, 15))); // 60, none cached
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 60);
        backend.selectAll();
        backend.beginDragOut(10);
        QCOMPARE(backend.dragOutCount(), 0);
        QVERIFY(backend.noticeMessage().contains("Too many of these photos still need downloading"));
        // Fifty is still allowed.
        backend.clearNotice();
        for (int i = 50; i < 60; ++i)
            backend.toggleSelected(i);
        QCOMPARE(backend.selectedCount(), 50);
        backend.beginDragOut(10);
        QVERIFY(!backend.noticeMessage().contains("Too many"));
    }

    // [ and ] and the timeline rail focus a month's first photo, also in All, where a row can
    // start in the month before; the step from a photo finds the month above or below it.
    void monthJumpsFocusTheMonthsFirstPhoto() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        // Jan 2 and 1 2025 (0-5), Dec 31 and 30 2024 (6-11), 3 photos a day.
        const QVector<SyncRow> rows = syncRows("m", QDate(2025, 1, 2), 4, 3);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 12);
        chitra::PhotoRowModel *model = backend.rowModel();

        QCOMPARE(model->adjacentYearMonth(0, 1), 202412);
        QCOMPARE(model->adjacentYearMonth(5, 1), 202412);
        QCOMPARE(model->adjacentYearMonth(6, -1), 202501);
        QCOMPARE(model->adjacentYearMonth(11, -1), 202501);
        QCOMPARE(model->adjacentYearMonth(0, -1), -1);
        QCOMPARE(model->adjacentYearMonth(11, 1), -1);
        QCOMPARE(model->adjacentYearMonth(12, 1), -1);

        model->setColumns(5);
        for (const char *granularity : {"days", "all"}) {
            backend.setGridGranularity(QString::fromLatin1(granularity));
            backend.setFocusedIndex(0);
            QVERIFY(backend.jumpToYearMonth(2024, 12) >= 0);
            QCOMPARE(backend.focusedIndex(), 6); // All's second row starts at 5, still January
            QCOMPARE(model->compositeKeyAt(backend.focusedIndex()), "icloud|" + rows[6].id);
            backend.setFocusedIndex(11);
            QVERIFY(backend.jumpToYearMonth(2025, 1) >= 0);
            QCOMPARE(backend.focusedIndex(), 0);
            QVERIFY(backend.jumpToYear(2024) >= 0);
            QCOMPARE(backend.focusedIndex(), 6);
        }
    }

    void infoPanelTapTogglesHoldPeeksAndRemembersTheDrawer() {
        QTemporaryDir dir;
        const QString settings = dir.filePath("settings.ini");
        {
            chitra::InfoPanel info(nullptr, nullptr, settings);
            QVERIFY(!info.isOpen());
            info.setPeekHoldMs(60 * 60 * 1000); // every release is a tap
            info.keyPressed();
            QVERIFY(info.isOpen()); // opens on the way down, so a peek shows at once
            info.keyReleased();
            QVERIFY(info.isOpen()); // tap: stays open
            info.keyPressed();
            info.keyReleased();
            QVERIFY(!info.isOpen()); // tap again: closed

            info.setPeekHoldMs(0); // every release is a hold
            info.keyPressed();
            QVERIFY(info.isOpen());
            info.keyReleased();
            QVERIFY(!info.isOpen()); // peek from closed: back to closed
            info.toggle();
            QVERIFY(info.isOpen());
            info.keyPressed();
            info.keyReleased();
            QVERIFY(info.isOpen()); // a hold while open leaves it open
            info.keyReleased();     // a stray release (no press seen) changes nothing
            QVERIFY(info.isOpen());
        }
        chitra::InfoPanel again(nullptr, nullptr, settings);
        QVERIFY(again.isOpen()); // remembered across launches
    }

    // #455: a photo opened from the grid shows the wall clock where it was taken, the same as
    // `chitra show`, never UTC or this machine's zone.
    void gridPhotosKeepTheirCaptureTimeZone() {
        chitra::LightAsset there;
        there.tzOffsetSec = -(9 * 3600 + 1800);
        chitra::GridPhotos packed;
        packed.add(there);
        QCOMPARE(packed.photo(0).toLightAsset().tzOffsetSec, there.tzOffsetSec);
        there.tzOffsetSec = 0; // a zone corrected in iCloud alone must still refresh the grid
        packed.add(there);
        QVERIFY(packed.photo(0) != packed.photo(1));

        struct Shot { int offsetSec; QDateTime utc; QDateTime local; QString offset; };
        auto at = [](int day, int h, int m) { return QDateTime(QDate(2025, 3, day), QTime(h, m), QTimeZone::UTC); };
        const QVector<Shot> shots{
            {9 * 3600, at(20, 1, 15), at(20, 10, 15), "GMT+9"},
            {-8 * 3600, at(18, 20, 40), at(18, 12, 40), QString::fromUtf8("GMT\u22128")},
            {5 * 3600 + 1800, at(16, 6, 0), at(16, 11, 30), "GMT+5:30"},
            {9 * 3600, at(14, 20, 30), at(15, 5, 30), "GMT+9"},                          // next day here
            {-8 * 3600, at(12, 2, 0), at(11, 18, 0), QString::fromUtf8("GMT\u22128")},   // previous day
        };

        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("tz", QDate(2025, 3, 20), 1, shots.size());
        QVERIFY(seedICloudCatalog(dbPath, rows));
        for (int i = 0; i < shots.size(); ++i) {
            const int localDay = dayNumber(shots[i].local.date());
            QVERIFY(execSql(dbPath, QStringLiteral("UPDATE assets SET capture_epoch_ms = %1, tz_offset_sec = %2, "
                                                   "local_day = %3 WHERE asset_id = '%4';")
                                        .arg(shots[i].utc.toMSecsSinceEpoch())
                                        .arg(shots[i].offsetSec)
                                        .arg(localDay)
                                        .arg(rows[i].id)
                                        .toUtf8()));
        }

        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), int(shots.size()));
        chitra::InfoPanel *info = backend.info();
        info->toggle();
        const QLocale loc;
        auto text = [&] {
            const QVariantMap d = info->details();
            return QStringList{d.value("dateText").toString(), d.value("timeText").toString(),
                               d.value("offsetText").toString(),
                               backend.viewerAsset().value("dateText").toString()};
        };
        for (int i = 0; i < shots.size(); ++i) {
            const Shot &shot = shots[i];
            const QString key = "icloud|" + rows[i].id;
            const int index = backend.rowModel()->indexForKey(key);
            QVERIFY(index >= 0);
            const QStringList expected{loc.toString(shot.local.date(), QLocale::LongFormat),
                                       loc.toString(shot.local.time(), QLocale::ShortFormat), shot.offset};
            const QString shortText = loc.toString(shot.local, QLocale::ShortFormat);

            // The drawer beside the grid, then the viewer opened from it.
            backend.setFocusedIndex(index);
            QCOMPARE(info->details().value("key").toString(), key);
            QCOMPARE(text().mid(0, 3), expected);
            QCOMPARE(backend.rowModel()->assetAt(index).value("dateText").toString(), shortText);
            backend.openViewer(index);
            QCOMPARE(info->details().value("key").toString(), key);
            const QStringList fromGrid = text();
            QCOMPARE(fromGrid, expected + QStringList{shortText});
            backend.closeViewer();

            // `chitra show` reads the photo from the catalog instead of the grid.
            backend.openUris({chitra::showUri(key)});
            QVERIFY(backend.viewerOpen());
            QCOMPARE(info->details().value("key").toString(), key);
            QCOMPARE(text(), fromGrid);
            backend.closeViewer();
        }

        // A summary of several photos spans the days they were taken on, not this machine's.
        backend.selectAll();
        QTRY_COMPARE(info->details().value("dateRange").toString(),
                     QString::fromUtf8("%1 \u2013 %2").arg(loc.toString(shots.last().local.date(), QLocale::ShortFormat),
                                                            loc.toString(shots.first().local.date(), QLocale::ShortFormat)));
        backend.clearSelection();

        // An album has its own query into the grid.
        QByteArray album = "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'al', 'album', 'A');";
        album += "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'al', '"
            + rows[3].id.toUtf8() + "');";
        QVERIFY(execSql(dbPath, album));
        backend.openAlbum("icloud", "al");
        QTRY_COMPARE(backend.totalCount(), 1);
        backend.openViewer(0);
        QCOMPARE(text().mid(1, 2), (QStringList{loc.toString(QTime(5, 30), QLocale::ShortFormat), "GMT+9"}));
    }

    void infoPanelFormatsCoordinatesAndOffsets() {
        QCOMPARE(chitra::InfoPanel::gpsText(-33.8568, 151.2153), QString("33.8568° S, 151.2153° E"));
        QCOMPARE(chitra::InfoPanel::offsetText(3600), QString("GMT+1"));
        QCOMPARE(chitra::InfoPanel::offsetText(19800), QString("GMT+5:30"));
        QCOMPARE(chitra::InfoPanel::offsetText(-12600), QString("GMT−3:30"));
        QCOMPARE(chitra::InfoPanel::offsetText(0), QString("GMT"));
    }

    void navHistoryKeepsHowPlacesWereReachedAndCapsLength() {
        chitra::NavHistory h;
        QVERIFY(!h.canGoBack() && !h.canGoForward());
        chitra::NavEntry grid;
        chitra::NavEntry map;
        map.view = "map";
        map.jump = true;
        h.navigate(grid, map);
        QCOMPARE(h.size(), 2);
        QVERIFY(h.canGoBack() && !h.canGoForward());
        QVERIFY(h.current()->jump);

        // Leaving a place saves where the user is in it, but not how they got there.
        chitra::NavEntry panned = map;
        panned.jump = false;
        panned.mapZoom = 9;
        auto back = h.back(panned);
        QVERIFY(back && back->view == "all");
        QVERIFY(h.canGoForward() && !h.canGoBack());
        QVERIFY(!h.back(*back));
        auto fwd = h.forward(*back);
        QVERIFY(fwd && fwd->jump);
        QCOMPARE(fwd->mapZoom, 9.0);

        // A new step drops the forward ones.
        h.back(*fwd);
        chitra::NavEntry favorites;
        favorites.view = "favorites";
        h.navigate(grid, favorites);
        QCOMPARE(h.size(), 2);
        QVERIFY(!h.canGoForward());
        QCOMPARE(h.current()->view, QString("favorites"));
        QVERIFY(!h.current()->jump);

        for (int i = 0; i < 3 * chitra::NavHistory::kMaxEntries; ++i)
            h.navigate(favorites, favorites);
        QCOMPARE(h.size(), chitra::NavHistory::kMaxEntries);
        QCOMPARE(h.index(), chitra::NavHistory::kMaxEntries - 1);
        QVERIFY(!h.forward(favorites));
    }

    void photoRowModelLocatesPlacesBeforeTheyLoad() {
        // Two days of three and two photos; only the first day has loaded.
        auto snap = std::make_shared<chitra::CatalogSnapshot>();
        snap->setSkeleton({{20250315, 3}, {20250310, 2}});
        QVector<chitra::LightAsset> assets;
        for (int i = 0; i < 5; ++i) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QString("p%1").arg(i);
            a.localDay = i < 3 ? 20250315 : 20250310;
            a.captureEpochMs = 1000000 - i * 1000;
            assets.push_back(a);
        }
        chitra::GridPhotos loaded;
        for (int i = 0; i < 3; ++i) {
            loaded.add(assets[i]);
            snap->items[i] = loaded.items[i];
        }
        snap->text = loaded.text;
        snap->loaded = 3;
        chitra::PhotoRowModel model;
        model.resetSnapshot(snap);
        const auto locator = [&](int i) {
            return chitra::AssetLocator{"icloud|" + assets[i].assetId, assets[i].localDay, assets[i].captureEpochMs};
        };

        QVERIFY(model.isLoadedThrough(locator(1)));
        QCOMPARE(model.findAsset(locator(1)), 1);
        QVERIFY(!model.isLoadedThrough(locator(2))); // the next photo might share its time
        QVERIFY(!model.isLoadedThrough(locator(4)));
        QCOMPARE(model.indexNear(locator(4)), 3);    // its day, from the skeleton alone
        QCOMPARE(model.indexNear({QString(), 20250312, 0}), 3);   // a day that's gone: the next older one
        QCOMPARE(model.indexNear({QString(), 20240101, 0}), 4);   // older than everything
        QCOMPARE(model.indexNear({QString(), 20260101, 0}), 0);   // newer than everything
        QCOMPARE(model.indexNear({QString(), 20250315, 1000000 - 1500}), 2); // within a loaded day, by time
    }

    // Go to date (#41): the issue's forms and month names in the active language or
    // English are read; all-number forms other than year first are refused rather than
    // guessed, and a well-formed date that doesn't exist says why.
    // Each catalog's hint suggests dates the box accepts in that language (the language's
    // own month names, read with its locale): a year, a month and a day, and no other numbers.
    void goToDateExamplesParseInEveryLanguage() {
        const QString iso[] = {"2019", "2019-07", "2019-07-14"};
        const QHash<QString, QStringList> examples{
            {"en", {"2019", "Jul 2019", "14 July 2019"}},
            {"da", {"2019", "jul 2019", "14. juli 2019"}},
            {"de", {"2019", "Juli 2019", "14. Juli 2019"}},
            {"es", {"2019", "julio 2019", "14 julio 2019"}},
            {"fr", {"2019", "juillet 2019", "14 juillet 2019"}},
            {"it", {"2019", "luglio 2019", "14 luglio 2019"}},
            {"nl", {"2019", "juli 2019", "14 juli 2019"}},
            {"pt", {"2019", "julho 2019", "14 julho 2019"}},
            {"pt-BR", {"2019", "julho 2019", "14 julho 2019"}},
            {"ru", {"2019", "июль 2019", "14 июля 2019"}},
            {"ar", {"2019", "يوليو 2019", "14 يوليو 2019"}},
            {"hi", {"2019", "जुलाई 2019", "14 जुलाई 2019"}},
            // "2019年7月14日" isn't read (no spaces between its parts): the hint shows ISO dates.
            {"ja", {iso[0], iso[1], iso[2]}},
            {"ko", {iso[0], iso[1], iso[2]}},
            {"zh-CN", {iso[0], iso[1], iso[2]}},
            {"zh-TW", {iso[0], iso[1], iso[2]}},
        };
        const QString key = QStringLiteral("A year, month or day, like 2019, Jul 2019 or 14 July 2019");
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QFileInfoList catalogs = QDir(folder).entryInfoList({"*.json"}, QDir::Files);
        QCOMPARE(examples.size(), catalogs.size());
        for (const QFileInfo &file : catalogs) {
            const QString code = file.completeBaseName();
            QVERIFY2(examples.contains(code), qPrintable(code + ": no examples listed here"));
            QString text = readCatalog(file.filePath()).value(key).toString();
            const QLocale locale = Translator::formatLocale(code);
            const QStringList &mine = examples[code];
            // A year, a month and a day; the day goes first: it contains the month and the year.
            for (int i = 2; i >= 0; --i) {
                const QString where = code + ": " + mine[i];
                QVERIFY2(text.contains(mine[i]), qPrintable(where + " isn't in the hint"));
                text.remove(mine[i]);
                const chitra::DateQuery q = chitra::parseDateQuery(mine[i], locale);
                QVERIFY2(q.kind == (i == 0 ? chitra::DateQuery::Year : i == 1 ? chitra::DateQuery::Month
                                                                            : chitra::DateQuery::Day),
                         qPrintable(where + " isn't read as a year, a month or a day, as its place says"));
                QCOMPARE(q.year, 2019);
                QCOMPARE(q.month, i == 0 ? 0 : 7);
                QCOMPARE(q.day, i == 2 ? 14 : 0);
            }
            QVERIFY2(std::none_of(text.cbegin(), text.cend(), [](QChar c) { return c.isDigit(); }),
                     qPrintable(code + ": the hint has a date not listed here: " + text));
        }
    }

    void dateQueryReadsOnlyUnambiguousDates() {
        using Q = chitra::DateQuery;
        const QLocale en(QLocale::English, QLocale::UnitedStates);
        const QLocale da(QLocale::Danish, QLocale::Denmark);
        const QLocale ar(QLocale::Arabic, QLocale::Egypt);
        const QLocale vi(QLocale::Vietnamese, QLocale::Vietnam);
        struct Case {
            QString text;
            QLocale locale;
            Q::Kind kind;
            int year = 0, month = 0, day = 0;
        };
        const QVector<Case> cases = {
            {"2019", en, Q::Year, 2019},
            {"2019-07", en, Q::Month, 2019, 7},
            {"Jul 2019", en, Q::Month, 2019, 7},
            {"2019-07-14", en, Q::Day, 2019, 7, 14},
            {"14 July 2019", en, Q::Day, 2019, 7, 14},
            {"July 14, 2019", en, Q::Day, 2019, 7, 14},
            {"  jul.   2019 ", en, Q::Month, 2019, 7},
            {"sept 2019", en, Q::Month, 2019, 9},
            {"2019-7-4", en, Q::Day, 2019, 7, 4},
            {"14. juli 2019", da, Q::Day, 2019, 7, 14},
            {"maj 2020", da, Q::Month, 2020, 5},
            {"okt. 2020", da, Q::Month, 2020, 10},
            {"May 2020", da, Q::Month, 2020, 5}, // English still reads under Danish
            {ar.monthName(7) + QString::fromUtf8(" ٢٠١٩"), ar, Q::Month, 2019, 7},
            {QString::fromUtf8("١٤ ") + ar.monthName(7) + QString::fromUtf8(" ٢٠١٩"), ar, Q::Day, 2019, 7, 14},
            // Month names with a space in them, and one that another starts with.
            {vi.monthName(7) + " 2019", vi, Q::Month, 2019, 7},
            {"14 " + vi.monthName(10) + " 2019", vi, Q::Day, 2019, 10, 14},
            {vi.monthName(1) + ", 2019", vi, Q::Month, 2019, 1},
            {"", en, Q::Empty},
            {"   ", en, Q::Empty},
            {"07/14/2019", en, Q::Unrecognized},
            {"14-07-2019", en, Q::Unrecognized},
            {"14.07.2019", en, Q::Unrecognized},
            {"19", en, Q::Unrecognized},
            {"July", en, Q::Unrecognized},
            {"14 July", en, Q::Unrecognized},
            {"ju 2019", en, Q::Unrecognized},
            {"July June 2019", en, Q::Unrecognized},
            {"2019 2020 July", en, Q::Unrecognized},
            {"last christmas", en, Q::Unrecognized},
            {"2019-13", en, Q::Invalid},
            {"2019-00", en, Q::Invalid},
            {"2019-02-29", en, Q::Invalid},
            {"30 February 2020", en, Q::Invalid},
            {"0000", en, Q::Invalid},
        };
        QVERIFY2(vi.monthName(10).contains(' ') && vi.monthName(10).startsWith(vi.monthName(1)),
                 qPrintable(vi.monthName(10))); // the case the multiword rows above stand for
        for (const Case &c : cases) {
            const Q q = chitra::parseDateQuery(c.text, c.locale);
            QVERIFY2(q.kind == c.kind, qPrintable(QString("%1: kind %2").arg(c.text).arg(int(q.kind))));
            if (q.isValid())
                QVERIFY2(q.year == c.year && q.month == c.month && q.day == c.day, qPrintable(c.text));
        }

        // Read back in the locale, and the reason a date doesn't exist.
        const auto describe = [](const QString &text, const QLocale &locale) {
            return chitra::describeDateQuery(chitra::parseDateQuery(text, locale), locale);
        };
        QCOMPARE(describe("jul 2019", en), QString("July 2019"));
        QCOMPARE(describe("jul 2019", da), QString("juli 2019"));
        QCOMPARE(describe("2019-07-14", en), en.toString(QDate(2019, 7, 14), QLocale::LongFormat));
        QCOMPARE(describe("2019", en), QString("2019"));
        QCOMPARE(describe("30 February 2020", en), QString("February 2020 has no day 30"));
        QCOMPARE(describe("2019-07-00", en), QString("July 2019 has no day 0"));
        QCOMPARE(describe("2019-13", en), QString("Months run from 1 to 12"));
        QCOMPARE(describe("July", en), QString("A year, month or day, like 2019, Jul 2019 or 14 July 2019"));
        // Months read back as the grid labels them: year first where the language puts it
        // first, and the month's standalone name (Russian "июль", not "июля").
        const QLocale ja(QLocale::Japanese, QLocale::Japan);
        const QLocale ru(QLocale::Russian, QLocale::Russia);
        QCOMPARE(describe("2019-07", ja), QString("2019年7月"));
        QCOMPARE(describe("2019-07", QLocale(QLocale::Chinese, QLocale::China)), QString("2019年7月"));
        QCOMPARE(describe("2019-07", QLocale(QLocale::Korean, QLocale::SouthKorea)), QString("2019년 7월"));
        QCOMPARE(describe("2019-02-30", ja), QString("2019年2月 has no day 30"));
        QCOMPARE(describe("июля 2019", ru), QString("июль 2019"));

        // The period each form covers.
        const Q feb = chitra::parseDateQuery("Feb 2020", en);
        QCOMPARE(feb.firstLocalDay(), 20200201);
        QCOMPARE(feb.lastLocalDay(), 20200229);
        const Q year = chitra::parseDateQuery("2019", en);
        QCOMPARE(year.firstLocalDay(), 20190101);
        QCOMPARE(year.lastLocalDay(), 20191231);
        const Q day = chitra::parseDateQuery("2019-07-14", en);
        QCOMPARE(day.firstLocalDay(), 20190714);
        QCOMPARE(day.lastLocalDay(), 20190714);
    }

    // Go to date at 300k: the oldest day on or after the target, its first photo in grid
    // order, from the day skeleton alone; past the newest photo, the newest one. Undated
    // photos (local_day 0, last in the grid) never match.
    void photoRowModelGoesToDateAt300k() {
        constexpr int kDated = 300000;
        constexpr int kUndated = 500;
        QVector<chitra::LightAsset> items;
        items.reserve(kDated + kUndated);
        // Uneven days with gaps of up to two days, over ~13 years.
        QDate day(2026, 12, 9);
        int dayIndex = 0;
        while (items.size() < kDated) {
            const int perDay = qMin(1 + (dayIndex * 37) % 120, kDated - int(items.size()));
            for (int k = 0; k < perDay; ++k) {
                chitra::LightAsset a;
                a.sourceId = QStringLiteral("icloud");
                a.assetId = QString::number(items.size());
                a.localDay = dayNumber(day);
                a.captureEpochMs = qint64(dayIndex) * -86400000LL - k;
                items.push_back(std::move(a));
            }
            day = day.addDays(-1 - (dayIndex % 3));
            ++dayIndex;
        }
        for (int k = 0; k < kUndated; ++k) {
            chitra::LightAsset a;
            a.sourceId = QStringLiteral("icloud");
            a.assetId = QStringLiteral("undated-%1").arg(k);
            a.captureEpochMs = -k;
            items.push_back(std::move(a));
        }
        chitra::PhotoRowModel model;
        model.setColumns(6);
        model.setAssets(items);
        QCOMPARE(model.totalAssets(), kDated + kUndated);
        const QDate oldest = QDate::fromString(QString::number(items[kDated - 1].localDay), "yyyyMMdd");
        QVERIFY(oldest.isValid() && oldest.year() < 2015);

        // Every target from before the oldest photo to after the newest, by brute force.
        const auto expected = [&](int target, bool *earlier) {
            *earlier = false;
            int found = -1;
            for (int i = 0; i < kDated; ++i) {
                if (items[i].localDay >= target && (i == 0 || items[i].localDay != items[i - 1].localDay))
                    found = i; // the first photo of each day still on or after the target
            }
            if (found < 0) {
                *earlier = true;
                return 0;
            }
            return found;
        };
        QVector<int> targets;
        for (QDate d = oldest.addDays(-3); d <= QDate(2026, 12, 12); d = d.addDays(97))
            targets << dayNumber(d);
        targets << dayNumber(oldest) << dayNumber(oldest.addDays(1)) << 20261209 << 20261210 << 20261208 << 20000101;
        for (int target : targets) {
            bool wantEarlier = false;
            const int want = expected(target, &wantEarlier);
            bool earlier = true;
            QCOMPARE(model.indexOnOrAfterDay(target, &earlier), want);
            QCOMPARE(earlier, wantEarlier);
            QVERIFY(model.assetRef(want).localDay > 0);
        }
        bool earlier = false;
        QCOMPARE(model.indexOnOrAfterDay(20300101, &earlier), 0);
        QVERIFY(earlier);

        // The lookup is a binary search over days: thousands per frame at 300k.
        QElapsedTimer timer;
        timer.start();
        qint64 sum = 0;
        for (int i = 0; i < 10000; ++i)
            sum += model.indexOnOrAfterDay(dayNumber(oldest.addDays(i % 4700)));
        QVERIFY(sum > 0);
#ifdef NDEBUG
        QVERIFY2(timer.elapsed() < kLayoutBlowupGuardMs,
                 qPrintable(QStringLiteral("10k go-to-date lookups at 300k took %1 ms").arg(timer.elapsed())));
#endif

        // A view of only undated photos, and an empty one, have nowhere to go.
        chitra::PhotoRowModel undated;
        undated.setAssets(items.mid(kDated));
        QCOMPARE(undated.indexOnOrAfterDay(20190101), -1);
        chitra::PhotoRowModel empty;
        QCOMPARE(empty.indexOnOrAfterDay(20190101), -1);
    }

    // Go to date through the backend: focus by asset identity in Days, All, Months (which
    // opens Days) and an album; the grid is asked to show the day's heading; a miss says
    // where it landed; a date that isn't one changes nothing; Back returns.
    void backendGoToDateFocusesThePhotoInEveryView() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        // 2024-02-10 .. 2025-03-15, three photos a day, with July 2024 left out.
        QVector<SyncRow> rows;
        for (const SyncRow &r : syncRows("go", QDate(2025, 3, 15), 400, 3)) {
            if (r.localDay / 100 != 202407)
                rows.push_back(r);
        }
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto idOn = [&](int localDay) {
            for (const SyncRow &r : rows)
                if (r.localDay == localDay)
                    return r.id; // k = 0, the latest that day: first in grid order
            return QString();
        };
        // Recently Added and Edited filter but keep capture order: added most recently is
        // the oldest photo here, so a view sorted by added time would fail the lookups.
        const QByteArray now = QByteArray::number(QDateTime::currentMSecsSinceEpoch());
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET added_epoch_ms = " + now + " - 3000 WHERE asset_id = '" + idOn(20250301).toUtf8() + "';"
            "UPDATE assets SET added_epoch_ms = " + now + " - 2000 WHERE asset_id = '" + idOn(20241105).toUtf8() + "';"
            "UPDATE assets SET added_epoch_ms = " + now + " - 1000 WHERE asset_id = '" + idOn(20240610).toUtf8() + "';"
            "UPDATE assets SET has_adjustments = 1 WHERE asset_id IN ('" + idOn(20240301).toUtf8() + "', '"
            + idOn(20240901).toUtf8() + "');"));
        QVERIFY(execSql(dbPath,
            "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'trip', 'album', 'Trip');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'trip', '" + idOn(20240901).toUtf8()
            + "'), ('icloud', 'trip', '" + idOn(20240620).toUtf8() + "');"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE(model->loadedCount(), int(rows.size()));
        QSignalSpy positions(&backend, &chitra::Backend::navigationPositionRequested);
        const auto focusedId = [&] { return model->compositeKeyAt(backend.focusedIndex()).section('|', 1); };
        const auto headerRowOf = [&](int index) {
            const int row = model->rowForAssetIndex(index);
            return model->rowAt(row - 1).isHeader ? row - 1 : row;
        };
        backend.setFocusedIndex(5);

        // Days: the day itself, with its heading at the top and no notice.
        QVERIFY(backend.goToDate("2024-06-10"));
        QCOMPARE(focusedId(), idOn(20240610));
        QCOMPARE(positions.count(), 1);
        QCOMPARE(positions.last().at(0).toInt(), headerRowOf(backend.focusedIndex()));
        QVERIFY(model->rowAt(positions.last().at(0).toInt()).isHeader);
        QVERIFY(backend.noticeMessage().isEmpty());
        // A year starts at its first day with photos; a month with none, at the next day.
        QVERIFY(backend.goToDate("2019"));
        QCOMPARE(focusedId(), idOn(20240210));
        QVERIFY(backend.noticeMessage().isEmpty() == false); // nothing from 2019
        backend.clearNotice();
        QVERIFY(backend.goToDate("Jul 2024"));
        QCOMPARE(focusedId(), idOn(20240801));
        QVERIFY(!backend.noticeMessage().isEmpty());
        backend.clearNotice();
        QVERIFY(backend.goToDate("2024"));
        QCOMPARE(focusedId(), idOn(20240210));
        QVERIFY(backend.noticeMessage().isEmpty());
        // Past the newest photo: the newest, and say so.
        QVERIFY(backend.goToDate("2031-01-01"));
        QCOMPARE(focusedId(), idOn(20250315));
        QCOMPARE(backend.focusedIndex(), 0);
        QVERIFY(!backend.noticeMessage().isEmpty());
        // The next jump replaces that notice: one that lands on its day clears it.
        QVERIFY(backend.goToDate("2024-06-10"));
        QVERIFY(backend.noticeMessage().isEmpty());
        // An error that is up stays up: the notice would replace it unread.
        backend.reportPlaybackError("boom");
        const QString error = backend.errorMessage();
        QVERIFY(!error.isEmpty());
        QVERIFY(backend.goToDate("2019"));
        QCOMPARE(focusedId(), idOn(20240210));
        QCOMPARE(backend.errorMessage(), error);
        backend.clearNotice();
        QVERIFY(backend.errorMessage().isEmpty());

        // Not a date: nothing moves and no history step is added.
        const int before = backend.focusedIndex();
        const int signalsBefore = positions.count();
        QVERIFY(!backend.goToDate("2024-02-30"));
        QVERIFY(!backend.goToDate("07/14/2024"));
        QCOMPARE(backend.focusedIndex(), before);
        QCOMPARE(positions.count(), signalsBefore);
        QVERIFY(!backend.describeDate("2024-02-30").value("valid").toBool());
        QVERIFY(backend.describeDate("2024-02-30").value("error").toBool());
        QVERIFY(!backend.describeDate("").value("error").toBool());
        QVERIFY(backend.describeDate("Jul 2024").value("valid").toBool());

        // Back retraces the jumps: before 2019, 10 June 2024; before that, the newest photo.
        backend.goBack();
        QTRY_COMPARE(focusedId(), idOn(20240610));
        backend.goBack();
        QTRY_COMPARE(focusedId(), idOn(20250315));

        // All Photos (no headings): the row holding the photo.
        backend.setGridGranularity("all");
        QVERIFY(backend.goToDate("2024-11-05"));
        QCOMPARE(focusedId(), idOn(20241105));
        QCOMPARE(positions.last().at(0).toInt(), model->rowForAssetIndex(backend.focusedIndex()));

        // Months opens Days at the photo, as a month card does.
        backend.setGridGranularity("months");
        QVERIFY(backend.goToDate("14 September 2024"));
        QCOMPARE(backend.gridGranularity(), QString("days"));
        QCOMPARE(focusedId(), idOn(20240914));
        QCOMPARE(positions.last().at(0).toInt(), headerRowOf(backend.focusedIndex()));
        backend.goBack();
        QCOMPARE(backend.gridGranularity(), QString("months"));

        // Recently Added and Edited: their own photos, by capture date.
        backend.setGridGranularity("days");
        // Until the view's first photos arrive the old view's still show: no jump into those.
        backend.setView("recent");
        QVERIFY(backend.viewLoading());
        const int positionsBefore = positions.count();
        QVERIFY(!backend.goToDate("2024-07"));
        QCOMPARE(positions.count(), positionsBefore);
        QTRY_VERIFY(!backend.viewLoading());
        QCOMPARE(backend.totalCount(), 3);
        QVERIFY(backend.goToDate("2024-07"));
        QCOMPARE(focusedId(), idOn(20241105));
        QVERIFY(backend.goToDate("2024-11-06"));
        QCOMPARE(focusedId(), idOn(20250301));
        QVERIFY(backend.goToDate("June 2024"));
        QCOMPARE(focusedId(), idOn(20240610));
        backend.clearNotice();
        backend.setView("edited");
        QTRY_COMPARE(backend.totalCount(), 2);
        QVERIFY(backend.goToDate("2024-05"));
        QCOMPARE(focusedId(), idOn(20240901));
        QVERIFY(backend.goToDate("2024-03-01"));
        QCOMPARE(focusedId(), idOn(20240301));
        QVERIFY(backend.goToDate("2025"));
        QCOMPARE(focusedId(), idOn(20240901)); // nothing since: the newest, earlier
        backend.clearNotice();
        backend.setView("all");
        QTRY_COMPARE(backend.totalCount(), int(rows.size())); // the album below also has two

        // An album: its own photos only.
        backend.openAlbum("icloud", "trip");
        QTRY_COMPARE(backend.totalCount(), 2);
        QVERIFY(backend.goToDate("2024-06-01"));
        QCOMPARE(focusedId(), idOn(20240620));
        QVERIFY(!backend.noticeMessage().isEmpty()); // landed on a later day
        backend.clearNotice();
        QVERIFY(backend.goToDate("2024-10"));
        QCOMPARE(focusedId(), idOn(20240901)); // nothing since: the newest, earlier
        QVERIFY(!backend.noticeMessage().isEmpty());
    }

    // A view whose photos have no date: go to date says so, and nothing moves.
    void backendGoToDateWithOnlyUndatedPhotos() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("undated", QDate(2024, 5, 1), 2, 2)));
        QVERIFY(execSql(dbPath, "UPDATE assets SET local_day = 0;"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 4);
        backend.setFocusedIndex(1);
        QSignalSpy positions(&backend, &chitra::Backend::navigationPositionRequested);
        QVERIFY(!backend.canGoBack());

        QVERIFY(backend.goToDate("2024"));
        QCOMPARE(backend.focusedIndex(), 1);
        QCOMPARE(positions.count(), 0);
        QVERIFY(!backend.canGoBack());
        QCOMPARE(backend.noticeMessage(), QString("No photos here have a date."));
    }

    // Go to date during a startup load, onto a photo that hasn't loaded yet: the Info panel
    // and favorite/delete hear about it once it has, and leaving before then still lets
    // Back return to it.
    void backendGoToDateBeforeThePhotoHasLoaded() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("late", QDate(2025, 3, 15), 1000, 3);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        FakeFilePicker picker;
        {
            chitra::Backend backend(opts, &picker);
            chitra::PhotoRowModel *model = backend.rowModel();
            QCOMPARE(model->totalAssets(), int(rows.size()));
            // The rest arrive in chunks, through the event loop once the constructor returns.
            QVERIFY(model->loadedCount() < model->totalAssets());
            QSignalSpy focus(&backend, &chitra::Backend::focusChanged);

            QVERIFY(backend.goToDate("2022-07-01"));
            const int index = backend.focusedIndex();
            QVERIFY(!model->isLoaded(index));
            QCOMPARE(model->localDayAt(index), 20220701);
            const int signalsBefore = focus.count();
            QTRY_COMPARE(model->loadedCount(), int(rows.size()));
            QVERIFY(focus.count() > signalsBefore);
            QCOMPARE(model->compositeKeyAt(index), QString("icloud|late-0988-000"));
        }

        // Again from a fresh start, leaving for Favorites before the photo loads.
        chitra::Backend again(opts, &picker);
        QVERIFY(again.rowModel()->loadedCount() < again.rowModel()->totalAssets());
        QVERIFY(again.goToDate("2022-07-01"));
        QVERIFY(!again.rowModel()->isLoaded(again.focusedIndex()));
        again.setView("favorites");
        QTRY_COMPARE(again.activeView(), QString("favorites"));
        again.goBack();
        QCOMPARE(again.activeView(), QString("all"));
        QTRY_COMPARE(again.rowModel()->loadedCount(), int(rows.size()));
        QTRY_COMPARE(again.rowModel()->compositeKeyAt(again.focusedIndex()), QString("icloud|late-0988-000"));
    }

    // #478: Back to a grid whose top photo comes after the first part of the load. Its place in
    // its day puts it there at once, and the photo itself decides when it has loaded.
    void backReturnsToAPhotoBeyondTheFirstPart_data() {
        QTest::addColumn<QString>("change"); // while away
        QTest::addColumn<bool>("moves");     // once the photo has loaded
        QTest::addColumn<bool>("exact");
        QTest::newRow("nothing changed") << "" << false << true;
        QTest::newRow("a newer photo that day is gone") << "newer" << true << true;
        QTest::newRow("the photo is gone") << "top" << true << false;
    }
    void backReturnsToAPhotoBeyondTheFirstPart() {
        QFETCH(QString, change);
        QFETCH(bool, moves);
        QFETCH(bool, exact);
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("far", QDate(2026, 11, 30), 100, 30))); // 3,000 photos
        QSemaphore rest;
        std::atomic<bool> held = false;
        opts.afterLoaderFirstPart = [&] { if (held) rest.acquire(); };
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        const auto release = qScopeGuard([&] { rest.release(100); });
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE(model->loadedCount(), 3000);
        model->setColumns(5);
        const int top = 2500 + 15; // the fourth row of its day
        const int row = model->rowForAssetIndex(top);
        const QString key = model->compositeKeyAt(top);
        QCOMPARE(model->rowAt(row).startIndex, top);
        backend.noteViewportTop(row, 2026, 9, 37);
        backend.setView("favorites");
        QTRY_VERIFY(backend.activeView() == "favorites" && !backend.viewLoading());
        if (!change.isEmpty()) {
            const int gone = change == "top" ? top : top - 15; // read from the other view's catalog
            const QString id = QString("far-%1-%2").arg(gone / 30, 4, 10, QChar('0')).arg(gone % 30, 3, 10, QChar('0'));
            QVERIFY(execSql(dbPath, QString("DELETE FROM assets WHERE asset_id = '%1';").arg(id).toUtf8()));
        }

        held = true;
        QSignalSpy positions(&backend, &chitra::Backend::navigationPositionRequested);
        backend.goBack();
        QTRY_VERIFY(backend.activeView() == "all" && !backend.viewLoading());
        QVERIFY(!model->isLoaded(top));
        QCOMPARE(positions.count(), 1);
        QCOMPARE(positions.at(0).at(0).toInt(), row);
        QCOMPARE(positions.at(0).at(4).toReal(), 37.0);
        QCOMPARE(positions.at(0).at(5).toBool(), false);
        backend.noteViewportTop(row, 2026, 9, 37); // as the window says once it is there
        held = false;
        rest.release(100);
        QTRY_COMPARE(model->loadedCount(), change.isEmpty() ? 3000 : 2999);
        QCoreApplication::processEvents();
        QCOMPARE(positions.count(), moves ? 2 : 1);
        if (exact) {
            QCOMPARE(positions.last().at(0).toInt(), model->rowForAssetIndex(model->indexForKey(key)));
            QCOMPARE(positions.last().at(4).toReal(), 37.0);
        } else {
            QVERIFY(model->rowAt(positions.last().at(0).toInt()).localDay == 20260908);
            QCOMPARE(positions.last().at(4).toReal(), 0.0);
        }
        if (moves)
            QCOMPARE(positions.last().at(5).toBool(), true);
    }

    void searchReadsWhatWasTyped_data() {
        QTest::addColumn<QString>("typed");
        QTest::addColumn<QString>("expected");
        QTest::addColumn<QString>("locale");
        const auto row = [](const char *name, const QString &typed, const QString &expected, const QString &locale = "en_US") {
            QTest::newRow(name) << typed << expected << locale;
        };
        row("description", "beach at sunset", "text(beach at sunset)");
        row("full name", "anna berg", "person(Anna Berg)");
        row("shared first name", "Anna", "person(Anna Berg|Anna Lind)");
        row("only first name", "ben on the beach", "person(Ben Ode) text(on the beach)");
        row("whole words", "bend annabel", "text(bend annabel)");
        row("name inside a sentence", "Anna Berg, Ben's birthday cake", "person(Anna Berg) person(Ben Ode) text(birthday cake)");
        row("only joining words left", "Anna Lind and Ben in 2021", "date(20210101-20211231) person(Anna Lind) person(Ben Ode)");
        row("title is no first name", "dr lunch", "text(dr lunch)");
        row("twice", "ben Ben", "person(Ben Ode)");
        row("unspaced script", QStringLiteral("\u82b1\u5b50\u306e\u8a95\u751f\u65e5"), QStringLiteral("person(\u82b1\u5b50) text(\u306e\u8a95\u751f\u65e5)"));
        row("year", "2019 snow", "date(20190101-20191231) text(snow)");
        row("month", "snow February 2020", "date(20200201-20200229) text(snow)");
        row("day", "2020-02-03", "date(20200203-20200203)");
        row("next year", "2027", "date(20270101-20271231)");
        row("too late", "2028", "text(2028)");
        row("too early", "1899 map", "text(1899 map)");
        row("short number", "route 66", "text(route 66)");
        row("german month", QStringLiteral("M\u00e4rz 2020"), "date(20200301-20200331)", "de_DE");
        row("english month in german", "March 2020", "date(20200301-20200331)", "de_DE");
        row("spanish month", "junio de 2021", "date(20210601-20210630)", "es_ES");
        row("japanese month", QStringLiteral("2021\u5e746\u6708"), "date(20210601-20210630)", "ja_JP");
        row("quoted", "\"green market\" Ben", "person(Ben Ode) words(green market)");
        row("quoted number and name", "\"ben 2019\"", "words(ben 2019)");
        row("curly quotes", QStringLiteral("\u201cexit\u201d door"), "words(exit) text(door)");
        row("open quote", "\"exit door", "text(\"exit door)");
        row("empty quotes", "\" \"", "");
        row("quotes part names", "anna \"x\" berg", "person(Anna Berg|Anna Lind) words(x) text(berg)");
        row("nothing", "   ", "");
    }
    void searchReadsWhatWasTyped() {
        QFETCH(QString, typed);
        QFETCH(QString, expected);
        QFETCH(QString, locale);
        const QStringList names{"Anna Berg", "Anna Lind", "Ben Ode", "Dr. Kay", QStringLiteral("\u82b1\u5b50")};
        QCOMPARE(described(chitra::parseSearch(typed, {}, names, QLocale(locale), 2026)), expected);
    }

    void searchAddsToTheChipsAndKeepsPlainWords() {
        const QStringList names{"Ben Ode", "Rose"};
        const QLocale en(QLocale::English);
        const auto first = chitra::parseSearch("Ben 2019", {}, names, en, 2026);
        // A new date replaces the old one; the same person isn't added twice.
        const auto second = chitra::parseSearch("ben 2020 snow", first.chips, names, en, 2026);
        QCOMPARE(described(second), QString("date(20200101-20201231) person(Ben Ode) text(snow)"));
        // Names inside one another: the longest, and what is left of it is nobody else.
        const QStringList nested{"Maria", "Anna Maria", QStringLiteral("\u592a\u90ce"), QStringLiteral("\u5c71\u7530\u592a\u90ce")};
        const auto read = [&](const QString &typed) { return described(chitra::parseSearch(typed, {}, nested, en, 2026)); };
        QCOMPARE(read(QStringLiteral("\u5c71\u7530\u592a\u90ce\u306e\u5199\u771f")),
                 QStringLiteral("person(\u5c71\u7530\u592a\u90ce) text(\u306e\u5199\u771f)"));
        QCOMPARE(read(QStringLiteral("\u592a\u90ce\u3068\u5c71\u7530\u592a\u90ce")),
                 QStringLiteral("person(\u592a\u90ce) person(\u5c71\u7530\u592a\u90ce)"));
        QCOMPARE(read("Anna Maria at sea"), QString("person(Anna Maria) text(at sea)"));
        QCOMPARE(read("maria and anna maria"), QString("person(Anna Maria) person(Maria)"));
        // Words turned back into text describe the picture, also where they'd be a name or a year.
        QCOMPARE(described(chitra::parseSearch("rose garden", {}, names, en, 2026)), QString("person(Rose) text(garden)"));
        QCOMPARE(described(chitra::parseSearch("rose garden", {}, names, en, 2026, {"rose"})), QString("text(rose garden)"));
        QCOMPARE(described(chitra::parseSearch("rose Rose", {}, names, en, 2026, {"rose"})), QString("person(Rose) text(rose)"));
    }

    // A search is a view: its photos in its order, one step of history, and Escape goes back to
    // the very row.
    void backendSearchShowsRankedPhotosAndGoesBack() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDate today(2026, 6, 1);
        opts.today = [&today] { return today; };
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 3, 15), 500, 5);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        SearchWorker worker(opts.dataDir);
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 2500, kWorkerMs);
        chitra::SearchController *search = backend.search();
        const auto shown = [&] {
            QStringList ids;
            for (int i = 0; i < model->totalAssets(); ++i)
                ids << model->compositeKeyAt(i).section('|', 1);
            return ids;
        };

        backend.setFocusedIndex(1501);
        const int topRow = model->rowForAssetIndex(1500);
        backend.noteViewportTop(topRow, 2024, 5);
        const chitra::SnapshotPtr library = model->snapshot();

        // Nothing changes until the answer is here.
        const QStringList found{rows[2000].id, rows[3].id, "gone", rows[900].id};
        worker.find(found);
        worker.hold(true);
        QSignalSpy viewChanged(&backend, &chitra::Backend::viewChanged);
        search->run("  dogs  playing ");
        QVERIFY(search->isRunning());
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        QVERIFY2(worker.asked().first().startsWith("query --json --text=dogs playing --top 1000"), qPrintable(worker.asked().first()));
        QCOMPARE(viewChanged.count(), 0);
        QCOMPARE(model->snapshot(), library);
        QCOMPARE(backend.gridGranularity(), QString("days"));
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(shown(), QStringList({rows[2000].id, rows[3].id, rows[900].id}));
        QVERIFY(!search->isRunning());
        QVERIFY(search->isRanked() && !search->isCapped());
        QCOMPARE(search->text(), QString("dogs playing"));
        QCOMPARE(search->problem(), QString());

        // No days in a ranked list, and nothing to switch; the user's choice stays.
        QCOMPARE(backend.gridGranularity(), QString("all"));
        QCOMPARE(model->rowCount(), 1);
        QVERIFY(model->yearBuckets().isEmpty()); // no timeline rail
        backend.setGridGranularity("years");
        QCOMPARE(backend.gridGranularity(), QString("all"));

        // The viewer steps in that order.
        backend.openViewer(0);
        backend.stepViewer(1);
        QCOMPARE(backend.viewerAsset().value("compositeKey").toString(), "icloud|" + rows[3].id);
        backend.closeViewer();
        QCOMPARE(backend.activeView(), QString("search"));

        // A catalog update keeps the order, and drops a photo deleted since.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + rows[3].id.toUtf8() + "';"));
        today = today.addDays(1); // the catalog is read again
        backend.refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QStringList({rows[2000].id, rows[900].id}), kWorkerMs);
        QCOMPARE(backend.gridGranularity(), QString("all"));

        worker.find({rows[42].id});
        search->run("cats");
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QStringList{rows[42].id}, kWorkerMs);

        // Back at once, without reading the library again, to the same row and photo.
        QSignalSpy position(&backend, &chitra::Backend::navigationPositionRequested);
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(model->totalAssets(), 2500);
        QCOMPARE(position.count(), 1);
        QVERIFY(std::abs(position.first().first().toInt() - topRow) <= 1);
        QCOMPARE(backend.focusedIndex(), 1501);
        QCOMPARE(backend.gridGranularity(), QString("days"));
        QVERIFY(search->chips().isEmpty() && search->text().isEmpty());
        // It then catches up on what changed meanwhile.
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 2499, kWorkerMs);
        QVERIFY(!backend.canGoBack());
        backend.goForward();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QStringList({rows[2000].id, rows[900].id}), kWorkerMs); // as it was when the photo was opened
        QCOMPARE(search->text(), QString("dogs playing"));
        backend.goBack();
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 2499, kWorkerMs);
        QCOMPARE(backend.activeView(), QString("all"));
    }

    // #475: a description shows only the photos that score as matches; other searches aren't cut.
    void backendSearchByDescriptionHasAScoreFloor() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 250, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        SearchWorker worker(opts.dataDir);
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 250, kWorkerMs);
        chitra::SearchController *search = backend.search();
        const auto shown = [&] {
            QStringList ids;
            for (int i = 0; i < model->totalAssets(); ++i)
                ids << model->compositeKeyAt(i).section('|', 1);
            return ids;
        };
        const auto run = [&](const QString &words) {
            const qsizetype asked = worker.asked().size();
            search->run(words);
            return QTest::qWaitFor([&] { return worker.asked().size() > asked && !search->isRunning(); }, kWorkerMs);
        };

        const QStringList found{rows[7].id, rows[3].id, rows[9].id, rows[1].id, rows[5].id};
        worker.find(found, {0.15, 0.1, 0.09, 0.0899, 0.01});
        QVERIFY(run("dogs"));
        QCOMPARE(shown(), found.mid(0, 3));
        QVERIFY(!search->isCapped());

        // Text in photos is found by the words, whatever the score.
        QVERIFY(run("\"exit\""));
        QCOMPARE(model->totalAssets(), 5);

        worker.find(found, {0.0899, 0.05, 0.04, 0.02, 0.01});
        QVERIFY(run("unicorns"));
        QCOMPARE(backend.activeView(), QString("search"));
        QCOMPARE(model->totalAssets(), 0);
        QCOMPARE(search->problem(), QString());

        // More matches than are shown: still capped. As many ranked photos but fewer matches: not.
        QStringList many;
        for (int i = 0; i < 250; ++i)
            many << rows[i].id;
        worker.find(many, QList<double>(250, 0.1));
        QVERIFY(run("sky"));
        QCOMPARE(model->totalAssets(), 200);
        QVERIFY(search->isCapped());
        worker.find(many, QList<double>(150, 0.1) + QList<double>(100, 0.08));
        QVERIFY(run("sea"));
        QCOMPARE(model->totalAssets(), 150);
        QVERIFY(!search->isCapped());
    }

    void backendSearchByChipsKeepsDays() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2); // Dec 29 to Jan 3
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Anna Berg'), "
                                "('icloud', 'p2', 'Anna Lind'), ('icloud', 'p3', 'Ben Ode');"));
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE(model->loadedCount(), 12);
        chitra::SearchController *search = backend.search();
        const auto labels = [&] {
            QStringList out;
            for (const QVariant &chip : search->chips())
                out << chip.toMap().value("label").toString();
            return out;
        };

        // A date needs no index, and shows days; the years in use give way to them.
        backend.setGridGranularity("years");
        search->run("2024");
        QTRY_COMPARE(backend.activeView(), QString("search"));
        QCOMPARE(model->totalAssets(), 6);
        QCOMPARE(backend.gridGranularity(), QString("days"));
        QVERIFY(!search->isRanked());
        QVERIFY(model->rowAt(0).isHeader);
        QCOMPARE(labels(), QStringList{"2024"});
        search->run("2025"); // instead of it
        QTRY_COMPARE(labels(), QStringList{"2025"});
        QTRY_VERIFY(!search->isRunning());
        QCOMPARE(model->totalAssets(), 6);
        QCOMPARE(model->compositeKeyAt(0), "icloud|" + rows[0].id);
        search->run("2024");
        QTRY_COMPARE(model->compositeKeyAt(0), "icloud|" + rows[6].id);

        // Chips add up, and are asked for together. Found worst first, shown by date.
        SearchWorker worker(opts.dataDir);
        worker.find({rows[8].id, rows[6].id, rows[0].id});
        search->run("anna Ben \"happy new\"");
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 2, kWorkerMs);
        QCOMPARE(model->compositeKeyAt(0), "icloud|" + rows[6].id);
        QCOMPARE(model->rowCount(), 4); // two days
        QCOMPARE(labels(), QStringList({"2024", "Anna", "Ben", "happy new"}));
        QVERIFY2(worker.asked().last().startsWith("query --json --person Anna Berg Anna Lind --person=Ben Ode "
                                                  "--ocr=\"happy new\" --from=2024-01-01 --to=2024-12-31"),
                 qPrintable(worker.asked().last()));

        // Without the date, the third photo; without anything, back to the library in years.
        search->removeChip(0, QString());
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 3, kWorkerMs);
        QCOMPARE(labels(), QStringList({"Anna", "Ben", "happy new"}));
        search->removeChip(2, QString());
        QTRY_COMPARE_WITH_TIMEOUT(labels().size(), 2, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        // Back to words, and they stay words.
        QCOMPARE(search->takeLastChipAsText(), QString("Ben"));
        QCOMPARE(labels(), QStringList{"Anna"});
        search->run("Ben");
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QCOMPARE(labels(), QStringList{"Anna"});
        QCOMPARE(search->text(), QString("Ben"));
        QVERIFY(search->isRanked());
        QCOMPARE(search->takeLastChipAsText(), QString("anna"));
        search->run("");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("all"), kWorkerMs);
        QCOMPARE(backend.gridGranularity(), QString("years"));
        QVERIFY(!backend.canGoBack()); // however often it changed, the search was one step
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 12, kWorkerMs);
    }

    void namedPeopleFollowMergesAndHaveAPicture() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, {}));
        QVERIFY(execSql(dbPath,
            "INSERT INTO people (source_id, person_id, full_name, display_name, merge_target, detection_type) VALUES "
            "('icloud', 'b', '', 'Bo', '', 1), ('icloud', 'a', 'anna', 'A', '', 1), ('icloud', 'rex', 'Rex', '', '', 3), "
            "('icloud', 'old', 'Annie', '', 'older', 1), ('icloud', 'older', '', '', 'a', 1), ('icloud', 'nobody', '', '', '', 1), "
            "('icloud', 'r1', 'Round', '', 'r2', 1), ('icloud', 'r2', '', '', 'r1', 1), ('icloud', 'z', 'Zoe', '', 'gone', NULL);"
            "INSERT INTO face_crops (source_id, crop_id, person_id, checksum, cached) VALUES "
            "('icloud', 'c1', 'b', 'v1', 0), ('icloud', 'c2', 'b', 'v2', 1), ('icloud', 'c3', 'b', 'v3', 1), " // the first here
            "('icloud', 'c0', 'old', 'v4', 1), ('icloud', 'c9', 'nobody', 'v5', 1), ('icloud', 'c8', 'z', 'v6', 0);"));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        const QVector<chitra::NamedPerson> people = db.loadNamedPeople();
        QCOMPARE(people, (QVector<chitra::NamedPerson>{{"a", "anna", "c0", "v4", false}, {"b", "Bo", "c2", "v2", false},
                                                        {"rex", "Rex", "", "", true}, {"r1", "Round", "", "", false},
                                                        {"z", "Zoe", "", "", false}}));
        QStringList listed; // by the command line, too
        QString error;
        chitra::query::Catalog catalog(dir.path(), dir.path());
        QVERIFY(catalog.open(&error));
        for (const QJsonValue &person : catalog.people(false, &error).value("people").toArray())
            listed << person["id"].toString();
        QCOMPARE(listed, QStringList({"a", "b", "rex", "r1", "z"}));
    }

    void faceImageIsCutToACircle() {
        QTemporaryDir dir;
        const QByteArray hash = QCryptographicHash::hash("icloud|A/b c?", QCryptographicHash::Sha256).toHex();
        const QString path = dir.filePath("faces/" + hash.mid(0, 2) + "/" + hash.mid(2, 2) + "/" + hash + ".jpg");
        QVERIFY(QDir().mkpath(QFileInfo(path).path()));
        QImage crop(300, 200, QImage::Format_RGB32); // cut from the middle: no black
        crop.fill(Qt::black);
        for (int x = 50; x < 250; ++x) {
            for (int y = 0; y < 200; ++y)
                crop.setPixelColor(x, y, y < 100 ? Qt::red : Qt::blue);
        }
        QVERIFY(crop.save(path, "JPG", 95));

        chitra::FaceImageProvider provider(dir.path());
        QVERIFY(provider.flags() & QQmlImageProviderBase::ForceAsynchronousImageLoading); // never on the GUI thread
        const QString url = chitra::FaceImageProvider::urlFor({"p", "P", "A/b c?", "v+1", false});
        QVERIFY(url.startsWith("image://face/"));
        const QImage face = provider.requestImage(url.mid(13), nullptr, QSize(120, 120));
        QCOMPARE(face.size(), QSize(120, 120));
        for (const QPoint corner : {QPoint(0, 0), QPoint(119, 0), QPoint(0, 119), QPoint(119, 119), QPoint(10, 10)})
            QCOMPARE(face.pixelColor(corner).alpha(), 0);
        QVERIFY(face.pixelColor(60, 20).red() > 200 && face.pixelColor(4, 50).red() > 200);
        QVERIFY(face.pixelColor(60, 100).blue() > 200 && face.pixelColor(115, 70).blue() > 200);
        QCOMPARE(face.pixelColor(60, 20).alpha(), 255);
        QVERIFY(provider.requestImage("missing?v", nullptr, QSize(120, 120)).isNull());
        QVERIFY(chitra::FaceImageProvider::urlFor({"p", "P", "", "", false}).isEmpty());
    }

    void backendPeopleOpensWithItsNumbers() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES "
                                "('icloud', 'p1', 'Anna', 1), ('icloud', 'p2', 'Anna', 1), ('icloud', 'p3', 'Ben', 1), "
                                "('icloud', 'p4', 'Cy', 1), ('icloud', 'rex', 'Rex', 3), ('icloud', 'u', '', 1);"));
        SearchWorker worker(opts.dataDir);
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 12, kWorkerMs);
        QCOMPARE(backend.peopleCount(), 4); // no pets
        const auto listed = [&] {
            QStringList out;
            for (const QVariant &person : backend.people()->people())
                out << person.toMap()["id"].toString() + ':' + person.toMap()["photos"].toString();
            return out.join(' ');
        };

        // The photos stay until the numbers are there.
        backend.setFocusedIndex(7);
        worker.people({{"p1", 2}, {"p2", 3}, {"p3", 3}, {"p4", -1}, {"rex", -1}}, 5, 12);
        worker.hold(true);
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        QVERIFY(worker.asked().first().startsWith("people --json --data-dir"));
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(model->totalAssets(), 12);
        // Escape, going somewhere else and searching each stop it.
        int asked = 1, stopped = 1; // that one is, by the first of these
        for (const std::function<void()> &elsewhere : {std::function<void()>([&] { backend.leaveSearch(); }),
                                                       std::function<void()>([&] { backend.setView("all"); }),
                                                       std::function<void()>([&] { backend.goToDate("2025-01-01"); backend.setFocusedIndex(7); }),
                                                       std::function<void()>([&] { backend.goBack(); backend.setFocusedIndex(7); }),
                                                       std::function<void()>([&] { backend.search()->run("2025"); })}) {
            backend.setView("people");
            ++asked; // out here: the macros look at what they are given more than once
            QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), asked, kWorkerMs);
            QVERIFY(backend.isPeopleOpening());
            elsewhere();
            QVERIFY(!backend.isPeopleOpening());
            ++stopped;
            QTRY_COMPARE_WITH_TIMEOUT(worker.stopped(), stopped, kWorkerMs);
        }
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(backend.focusedIndex(), 7);

        worker.hold(false);
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        QCOMPARE(listed(), QString("p2:3 p3:3 p1:2 p4:-1")); // most photos first, then by name
        QCOMPARE(backend.people()->problem(), QString());
        QCOMPARE(backend.people()->lookedAt(), 5);
        QCOMPARE(backend.people()->lookedAtOf(), 12);
        QCOMPARE(model->totalAssets(), 0); // so no shortcut acts on a photo
        QCOMPARE(backend.allCount(), 12);

        // One Anna of the two: asked for by id, one step of history, and back.
        worker.answer({{"ids", QJsonArray{rows[9].id, rows[2].id}}, {"weak", true}});
        backend.openPerson("p2", "Anna");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(model->totalAssets(), 2);
        QCOMPARE(model->compositeKeyAt(0), "icloud|" + rows[2].id); // by date
        QVERIFY(model->rowAt(0).isHeader);
        QVERIFY2(worker.asked().last().startsWith("query --json --person=p2 --data-dir"), qPrintable(worker.asked().last()));
        QCOMPARE(backend.search()->chips().first().toMap()["label"].toString(), QString("Anna"));
        QCOMPARE(backend.search()->byFace(), QString("unsure"));
        // Typing narrows it to photos of the same one.
        worker.find({rows[9].id});
        backend.search()->run("\"exit\"");
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 1, kWorkerMs);
        QVERIFY(worker.asked().last().startsWith("query --json --person=p2 --ocr="));
        QCOMPARE(backend.search()->byFace(), QString("likely"));
        asked = int(worker.asked().size());
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("people"));
        QCOMPARE(model->totalAssets(), 0);
        backend.goForward();
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 1, kWorkerMs);
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("people"));
        QCOMPARE(worker.asked().size(), asked); // neither way asks again

        // Out of People, past who was looked at, to the photo from before.
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(model->totalAssets(), 12);
        QCOMPARE(backend.focusedIndex(), 7);

        // Again: at once, with the numbers of last time, which change when the new ones differ.
        QSignalSpy changed(backend.people(), &chitra::PeopleController::peopleChanged);
        worker.hold(true);
        backend.setView("people");
        QCOMPARE(backend.activeView(), QString("people"));
        QCOMPARE(listed(), QString("p2:3 p3:3 p1:2 p4:-1"));
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), asked + 1, kWorkerMs);
        QTest::qWait(100);
        QCOMPARE(changed.count(), 0);
        worker.people({{"p1", 9}, {"p2", 3}, {"p3", 3}, {"p4", -1}}, 12, 12);
        backend.setView("people"); // picked again while open
        QTRY_COMPARE_WITH_TIMEOUT(listed(), QString("p1:9 p2:3 p3:3 p4:-1"), kWorkerMs);
        // Something going wrong now doesn't take the numbers away.
        worker.failPeople("internal", 70);
        backend.setView("people");
        QTRY_VERIFY_WITH_TIMEOUT(backend.debugLogs().join(' ').contains("Counting the photos of people failed"), kWorkerMs);
        QCOMPARE(listed(), QString("p1:9 p2:3 p3:3 p4:-1"));
        QCOMPARE(backend.people()->problem(), QString());
    }

    void backendPeopleWithoutAnIndexHasNames() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), 2, 2)));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES "
                                "('icloud', 'p1', 'Ben'), ('icloud', 'p2', 'anna');"
                                "INSERT INTO face_crops (source_id, crop_id, person_id, checksum, cached) VALUES ('icloud', 'c1', 'p1', 'v', 1);"));
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 4);
        backend.setView("people");
        QTRY_COMPARE(backend.activeView(), QString("people"));
        QCOMPARE(backend.people()->problem(), QString("no-index"));
        const QVariantList people = backend.people()->people();
        QCOMPARE(people.size(), 2);
        QCOMPARE(people[0].toMap(), (QVariantMap{{"id", "p2"}, {"name", "anna"}, {"face", ""}, {"photos", -1}}));
        QCOMPARE(people[1].toMap()["face"].toString(), QString("image://face/c1?v"));

        // `chitra index` ran in a terminal; the window is used again.
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 1}, {"p2", 0}}, 4, 4);
        backend.onWindowActivated();
        QTRY_COMPARE_WITH_TIMEOUT(backend.people()->problem(), QString(), kWorkerMs);
        QCOMPARE(backend.people()->people()[0].toMap()["name"].toString(), QString("Ben"));
        const qsizetype asked = worker.asked().size();
        backend.onWindowActivated(); // and not at every use
        QTest::qWait(50);
        QCOMPARE(worker.asked().size(), asked);
    }

    void backendPeopleFollowsTheCatalog() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), 2, 2)));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        opts.autoStartICloud = true;
        QVERIFY(!opts.syncExecutable.isEmpty());
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 1}});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        const auto names = [&] {
            QStringList out;
            for (const QVariant &person : backend.people()->people())
                out << person.toMap()["name"].toString();
            return out;
        };
        QCOMPARE(names(), QStringList{"Ben"});
        const auto sync = [&](int batch, const char *sql) {
            if (!write(dir.filePath(QStringLiteral("batch-%1.sql").arg(batch)), sql))
                return false;
            backend.refreshNow();
            return true;
        };
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
        // Named on the phone, and counted without being asked to.
        worker.people({{"p1", 1}, {"p2", 5}});
        QVERIFY(sync(1, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p2', 'Cy');"));
        QTRY_COMPARE_WITH_TIMEOUT(names(), QStringList({"Cy", "Ben"}), kWorkerMs);
        QCOMPARE(backend.peopleCount(), 2);
        // Renamed, with the same numbers.
        QVERIFY(sync(2, "UPDATE people SET full_name = 'Bea' WHERE person_id = 'p1';"));
        QTRY_COMPARE_WITH_TIMEOUT(names(), QStringList({"Cy", "Bea"}), kWorkerMs);
        // And no longer: the view is still there, with nobody in it.
        worker.people({});
        QVERIFY(sync(3, "UPDATE people SET full_name = '';"));
        QTRY_COMPARE_WITH_TIMEOUT(names(), QStringList(), kWorkerMs);
        QCOMPARE(backend.peopleCount(), 0);
        QCOMPARE(backend.activeView(), QString("people"));
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("all"));
        backend.goForward(); // there is nobody to go forward to
        QCOMPARE(backend.activeView(), QString("all"));
    }

    // Someone named while People is still opening is counted too, and so is someone named while
    // one of the people is looked at.
    void backendPeopleCountsWhoWasNamedMeanwhile() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        opts.autoStartICloud = true;
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 1}});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
        const auto listed = [&] {
            QStringList out;
            for (const QVariant &person : backend.people()->people())
                out << person.toMap()["name"].toString() + ':' + person.toMap()["photos"].toString();
            return out.join(' ');
        };
        const auto name = [&](int batch, const char *id, const char *who) {
            const QByteArray sql = QByteArray("INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', '") + id + "', '" + who + "');";
            if (!write(dir.filePath(QStringLiteral("batch-%1.sql").arg(batch)), sql))
                return false;
            backend.refreshNow();
            return true;
        };
        worker.hold(true);
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs); // it answers for Ben alone
        worker.people({{"p1", 1}, {"p2", 5}});
        QVERIFY(name(1, "p2", "Cy"));
        QTRY_COMPARE_WITH_TIMEOUT(backend.peopleCount(), 2, kWorkerMs);
        QVERIFY(backend.isPeopleOpening());
        QTRY_VERIFY_WITH_TIMEOUT(worker.asked().size() >= 2, kWorkerMs); // another, for both
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        QCOMPARE(listed(), QString("Cy:5 Ben:1"));

        worker.find({rows[0].id});
        backend.openPerson("p1", "Ben");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        worker.people({{"p1", 1}, {"p2", 5}, {"p3", 3}});
        QVERIFY(name(2, "p3", "Di"));
        QTRY_COMPARE_WITH_TIMEOUT(backend.peopleCount(), 3, kWorkerMs);
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("people"));
        QTRY_COMPARE_WITH_TIMEOUT(listed(), QString("Cy:5 Di:3 Ben:1"), kWorkerMs);
    }

    // Back from People is the search it was opened from; Escape is out of both.
    void backendPeopleGoesBackToTheSearchBefore() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 1}});
        worker.find({rows[1].id});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 4, kWorkerMs);
        for (const bool back : {true, false}) {
            backend.search()->run("beach");
            QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 1, kWorkerMs);
            backend.setView("people");
            QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
            if (back) {
                backend.goBack();
                QCOMPARE(backend.activeView(), QString("search"));
                QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 1, kWorkerMs);
                QCOMPARE(backend.rowModel()->compositeKeyAt(0), "icloud|" + rows[1].id);
                backend.goBack();
            } else {
                backend.leaveSearch();
            }
            QCOMPARE(backend.activeView(), QString("all"));
            QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 4, kWorkerMs);
        }
    }

    // Photos are counted in the library that is chosen, wherever it was chosen.
    void backendPeopleCountsTheChosenLibrary() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("p", QDate(2026, 11, 30), 3, 1) + syncRows("s", QDate(2026, 11, 29), 2, 1)));
        QVERIFY(execSql(dbPath, "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 's-%';"
                                "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 5}});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 5, kWorkerMs);
        const auto photos = [&] {
            const QVariantList people = backend.people()->people();
            return people.isEmpty() ? -2 : people.first().toMap()["photos"].toInt();
        };
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(photos(), 5, kWorkerMs);
        QVERIFY(!worker.asked().last().contains("--library"));
        worker.people({{"p1", 3}}); // chosen while they are on screen
        backend.setLibrary("personal");
        QCOMPARE(backend.activeView(), QString("people"));
        QTRY_COMPARE_WITH_TIMEOUT(photos(), 3, kWorkerMs);
        QVERIFY(worker.asked().last().contains("--library personal") || worker.asked().last().contains("--library=personal"));
        backend.setView("map"); // and elsewhere
        worker.people({{"p1", 2}});
        backend.setLibrary("shared");
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        QCOMPARE(photos(), 2); // never the other library's number first
        // Chosen while one of them is looked at, and back by history.
        worker.find({"s-0"});
        backend.openPerson("p1", "Ben");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        worker.people({{"p1", 5}});
        backend.setLibrary("both");
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("people"));
        QCOMPARE(photos(), -1); // not known yet
        QTRY_COMPARE_WITH_TIMEOUT(photos(), 5, kWorkerMs);
        QVERIFY(!worker.asked().last().contains("--library"));
    }

    void backendSearchDropsWhatIsNoLongerWanted() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        SearchWorker worker(opts.dataDir);
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 12, kWorkerMs);
        chitra::SearchController *search = backend.search();

        // A newer search stops the older one.
        worker.find({rows[1].id});
        worker.hold(true);
        search->run("first");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        search->run("second");
        QTRY_COMPARE_WITH_TIMEOUT(worker.stopped(), 1, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 2, kWorkerMs);
        // Escape stops it too, and what was there stays.
        backend.leaveSearch();
        QVERIFY(!search->isRunning());
        QTRY_COMPARE_WITH_TIMEOUT(worker.stopped(), 2, kWorkerMs);
        QCOMPARE(backend.activeView(), QString("all"));
        // As do going somewhere else, staying and opening a photo.
        const QVector<std::function<void()>> elsewhere{[&] { backend.setView("favorites"); }, [&] { backend.setView("favorites"); },
                                                       [&] { backend.setView("all"); }, [&] { backend.openViewer(0); }};
        for (const auto &go : elsewhere) {
            const qsizetype before = worker.asked().size();
            const int stopped = worker.stopped();
            search->run("third");
            QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), before + 1, kWorkerMs);
            go();
            QVERIFY(!search->isRunning());
            QVERIFY(search->text().isEmpty());
            QTRY_COMPARE_WITH_TIMEOUT(worker.stopped(), stopped + 1, kWorkerMs);
        }
        worker.hold(false);
        // Its photos being read already: the last moment to change one's mind.
        backend.closeViewer();
        connect(search, &chitra::SearchController::found, &backend, [&] { backend.setView("all"); });
        search->run("fourth");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().last().section(' ', 2, 2), QString("--text=fourth"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QTest::qWait(50);
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(model->totalAssets(), 12);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.viewLoading(), kWorkerMs);
    }

    // Whatever takes the user somewhere else ends a search: while the worker looks, and while the
    // photos it found are being read.
    void backendSearchEndsWhereverTheUserGoes() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE '%-001';"
                                "INSERT INTO sources (source_id, kind, label) VALUES ('icloud_shared', 'icloud_shared', 'Shared');"
                                "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'trip', 'album', 'Trip');"
                                "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT 'icloud', 'trip', asset_id FROM assets;"));
        SearchWorker worker(opts.dataDir);
        worker.find({rows[1].id});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 12, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(backend.hasSharedLibrary(), kWorkerMs);
        chitra::SearchController *search = backend.search();
        struct Step {
            const char *name;
            std::function<void()> from; // where the search is started
            std::function<void()> go;
        };
        const auto all = [&] { backend.setLibrary("both"); backend.setView("all"); backend.showSource(""); backend.closeViewer(); };
        const auto map = [&] { all(); backend.setView("map"); };
        const auto jumped = [&] { all(); backend.goToDate("2024-12-31"); };
        const Step steps[] = {
            {"view", all, [&] { backend.setView("favorites"); }},
            {"same view", all, [&] { backend.setView("all"); }},
            {"recently added", all, [&] { backend.setView("recent"); }},
            {"recently deleted", all, [&] { backend.setView("deleted"); }},
            {"review", all, [&] { backend.setView("deletions"); }},
            {"source", all, [&] { backend.showSource("icloud_shared"); }},
            {"album", all, [&] { backend.openAlbum("icloud", "trip"); }},
            {"places", all, [&] { backend.setView("map"); }},
            {"place of a photo", all, [&] { backend.showOnMap(1, 2); }},
            {"another place", map, [&] { backend.showOnMap(3, 4); }},
            {"back in places", [&] { map(); backend.showOnMap(3, 4); }, [&] { backend.goBack(); }},
            {"photo", all, [&] { backend.openViewer(2); }},
            {"photo from outside", all, [&] { backend.openViewerForKeys({"icloud|" + rows[2].id}); }},
            {"slideshow", all, [&] { backend.startSlideshow(); }},
            {"date", all, [&] { QVERIFY(backend.goToDate("2025-01-01")); }},
            {"year on the timeline", all, [&] { QVERIFY(backend.jumpToYear(2024) >= 0); }},
            {"month on the timeline", all, [&] { QVERIFY(backend.jumpToYearMonth(2024, 12) >= 0); }},
            {"year or month card", all, [&] { backend.recordNavigation(); }},
            {"back in a view", jumped, [&] { backend.goBack(); }},
            {"forward in a view", [&] { jumped(); backend.goBack(); }, [&] { backend.goForward(); }},
            {"back to a view", [&] { all(); backend.setView("favorites"); }, [&] { backend.goBack(); }},
            {"library", all, [&] { backend.setLibrary("personal"); }},
            {"library in places", map, [&] { backend.setLibrary("personal"); }},
            {"escape", all, [&] { backend.leaveSearch(); }},
        };
        QStringList survived;
        for (const bool reading : {false, true}) {
            for (const Step &step : steps) {
                const QByteArray where = QByteArray(step.name) + (reading ? ", photos being read" : ", worker running");
                step.from();
                QTRY_VERIFY2_WITH_TIMEOUT(!backend.viewLoading(), where, kWorkerMs);
                QSignalSpy found(search, &chitra::SearchController::found);
                const qsizetype asked = worker.asked().size();
                worker.hold(!reading);
                if (reading) // Backend was connected first: its read has begun
                    connect(search, &chitra::SearchController::found, &backend, step.go, Qt::SingleShotConnection);
                search->run("dogs");
                QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), asked + 1, kWorkerMs);
                if (reading)
                    QTRY_COMPARE_WITH_TIMEOUT(found.count(), 1, kWorkerMs);
                else
                    step.go();
                if (search->isRunning()) {
                    survived << where;
                    search->cancel();
                }
                worker.hold(false);
                QTest::qWait(30);
                QTRY_VERIFY2_WITH_TIMEOUT(!backend.viewLoading(), where, kWorkerMs);
                if (backend.activeView() == "search" && !survived.contains(where))
                    survived << where;
            }
        }
        QVERIFY2(survived.isEmpty(), qPrintable(survived.join("; ")));
    }

    // A search may be found while a large library still loads. Ended then, the library is read
    // again, and the user stays where they went meanwhile.
    void backendSearchEndedWhileTheLibraryLoadsKeepsThePlace() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 500, 5)));
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QCOMPARE(model->loadedCount(), 2000); // the first part; the rest arrives with the event loop
        auto result = std::make_shared<chitra::SearchResult>();
        result->query = chitra::parseSearch("2024", {}, {}, QLocale(QLocale::English), 2026);
        emit backend.search()->found(result);
        QSignalSpy top(&backend, &chitra::Backend::scrollToRowRequested);
        QSignalSpy position(&backend, &chitra::Backend::navigationPositionRequested);
        QVERIFY(backend.goToDate("2023-10-01"));
        QCOMPARE(position.count(), 1);
        const int row = position.first().first().toInt(), focused = backend.focusedIndex();
        QVERIFY(row > 0 && focused > 0);
        QTRY_COMPARE(model->loadedCount(), 2500);
        QTRY_VERIFY(!backend.viewLoading());
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(top.count(), 0);
        QCOMPARE(position.last().first().toInt(), row);
        QCOMPARE(backend.focusedIndex(), focused);
    }

    // A source has its own numbers in the sidebar, also after a search of everything.
    void backendSearchGivesASourceItsCountsBack() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            QVector<chitra::LightAsset> shared(3);
            for (int i = 0; i < shared.size(); ++i) {
                shared[i].sourceId = "icloud_shared";
                shared[i].assetId = QStringLiteral("sh-%1").arg(i);
                shared[i].localDay = 20240601 + i;
                shared[i].captureEpochMs = 1717200000000LL + i * 86400000LL;
            }
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", shared));
        }
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_favorite = asset_id IN ('sh-1', '" + rows[0].id.toUtf8() + "', '"
                                + rows[1].id.toUtf8() + "');"));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Anna');"));
        SearchWorker worker(opts.dataDir);
        worker.find({rows[1].id});
        worker.people({{"p1", 1}});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 12, kWorkerMs);
        backend.showSource("icloud_shared");
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 3, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.viewLoading(), kWorkerMs);
        QCOMPARE(backend.allCount(), 3);
        QCOMPARE(backend.favoritesCount(), 1);
        backend.search()->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 1, kWorkerMs);
        QCOMPARE(backend.allCount(), 12);
        QCOMPARE(backend.favoritesCount(), 2);
        backend.leaveSearch();
        QCOMPARE(backend.activeSourceId(), QString("icloud_shared"));
        QCOMPARE(backend.totalCount(), 3); // at once, and so are they
        QCOMPARE(backend.allCount(), 3);
        QCOMPARE(backend.favoritesCount(), 1);
        // The same for People, which is about everything too.
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.allCount(), 12, kWorkerMs);
        backend.leaveSearch();
        QCOMPARE(backend.activeSourceId(), QString("icloud_shared"));
        QCOMPARE(backend.allCount(), 3);
        QCOMPARE(backend.favoritesCount(), 1);
    }

    // A newer search while the photos of an older one are being read: they are not shown, and the
    // newer one goes on. The same when only the query is edited.
    void backendSearchReplacedWhileItsPhotosAreRead() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        worker.find({rows[1].id});
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 12, kWorkerMs);
        chitra::SearchController *search = backend.search();
        QStringList next{"second", ""};
        // Connected after Backend, so its read has begun.
        connect(search, &chitra::SearchController::found, &backend, [&] {
            if (next.isEmpty())
                return;
            const QString text = next.takeFirst();
            if (text.isEmpty()) {
                search->takeLastChipAsText();
            } else {
                worker.hold(true);
                search->run(text);
            }
        });
        QSignalSpy views(&backend, &chitra::Backend::viewChanged);
        search->run("first");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 2, kWorkerMs);
        QTest::qWait(100); // time enough for the read
        QCOMPARE(views.count(), 0);
        QCOMPARE(model->totalAssets(), 12);
        QVERIFY(search->isRunning());
        QCOMPARE(search->text(), QString("second"));
        next.clear();
        worker.find({rows[4].id, rows[5].id});
        // It read its answer before that: ask again.
        search->run("third");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 3, kWorkerMs);
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(views.count(), 1);
        QCOMPARE(model->compositeKeyAt(0), "icloud|" + rows[4].id);

        next = QStringList{""};
        search->run("2025"); // a chip, which goes back to text as soon as its photos are found
        QTRY_VERIFY_WITH_TIMEOUT(next.isEmpty(), kWorkerMs);
        QTest::qWait(100);
        QCOMPARE(views.count(), 1);
        QCOMPARE(search->chips().size(), 0);
        QCOMPARE(model->totalAssets(), 2);
    }

    void backendSearchTakesNamesOfPetsAsWords() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), 2, 2)));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES "
                                "('icloud', 'p1', 'Anna', 1), ('icloud', 'p2', 'Rex', 3);"));
        SearchWorker worker(opts.dataDir);
        worker.find({"s-0000-000"});
        chitra::Backend backend(opts, nullptr);
        backend.search()->run("Rex Anna");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(backend.search()->chips().size(), 1);
        QCOMPARE(backend.search()->text(), QString("Rex"));
        QVERIFY(worker.asked().last().startsWith("query --json --person=Anna --text=Rex "));
    }

    // Every way the library changes reaches the search, and an answer for another one is asked for again.
    void backendSearchFollowsTheLibrary() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("p", QDate(2026, 11, 30), 3, 1) + syncRows("s", QDate(2026, 11, 29), 2, 1)));
        QVERIFY(execSql(dbPath, "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 's-%';"));
        const QString sidecar = dir.filePath("fake-sync");
        QVERIFY(write(sidecar, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(**event): print(json.dumps(event), flush=True)\n"
            "for line in sys.stdin:\n"
            "    cmd = json.loads(line).get('cmd')\n"
            "    if cmd == 'auth_resume': emit(event='auth_state', state='authenticated')\n"
            "    elif cmd == 'sign_out':\n"
            "        emit(event='library_cleared')\n"
            "        emit(event='auth_state', state='needs_login')\n"
            "    elif cmd == 'shutdown': break\n")));
        QVERIFY(QFile::setPermissions(sidecar, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.syncExecutable = sidecar;
        opts.autoStartICloud = true;
        SearchWorker worker(opts.dataDir);
        worker.find({"p-0000-000", "p-0001-000", "p-0002-000", "s-0000-000", "s-0001-000"});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 5, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
        chitra::SearchController *search = backend.search(); // for both
        const auto count = [&](const QString &text) {
            search->run(text);
            return QTest::qWaitFor([&] { return !search->isRunning(); }) ? backend.totalCount() : -1;
        };

        backend.setView("map"); // chosen there
        backend.setLibrary("shared");
        backend.setView("all");
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 2, kWorkerMs);
        QCOMPARE(count("dogs"), 2);
        QVERIFY(worker.asked().last().contains("--top 50000")); // the worker can't tell the libraries apart

        // Back to it from another library: its photos there, not what is left of the old ones.
        backend.setView("favorites");
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 0, kWorkerMs);
        backend.setLibrary("personal");
        QTRY_VERIFY_WITH_TIMEOUT(!backend.viewLoading(), kWorkerMs);
        const qsizetype asked = worker.asked().size();
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("search"));
        QVERIFY(search->isOutdated()); // nothing is said about them until the others are here
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 3, kWorkerMs);
        QVERIFY(!search->isOutdated());
        QCOMPARE(worker.asked().size(), asked + 1);
        backend.goBack();
        backend.goForward(); // the same library: as it was
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 3, kWorkerMs);
        QCOMPARE(worker.asked().size(), asked + 1);

        worker.hold(true);
        search->run("cats");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), asked + 2, kWorkerMs);
        backend.signOut(true); // back to both, and nothing of the old library arrives later
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("needs_login"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 5, kWorkerMs);
        QCOMPARE(backend.activeView(), QString("all"));
        QVERIFY(!search->isRunning());
        worker.hold(false);
        QCOMPARE(count("dogs"), 5);
        QVERIFY(worker.asked().last().contains("--top 1000 "));
    }

    void backendSearchSaysWhyThereIsNothing_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<int>("exitCode");
        QTest::addColumn<QString>("problem");
        QTest::newRow("no index") << "index_missing" << 11 << "no-index";
        QTest::newRow("no model") << "model_missing" << 10 << "no-index";
        QTest::newRow("other version") << "index_mismatch" << 12 << "other-version";
        QTest::newRow("no text read") << "ocr_missing" << 17 << "no-text";
        QTest::newRow("no faces") << "faces_missing" << 18 << "no-faces";
        QTest::newRow("no reference picture") << "no_face_crops" << 20 << "no-picture";
        QTest::newRow("renamed since") << "unknown_person" << 19 << "";
        QTest::newRow("uv without the runtime") << "" << 2 << "no-runtime";
        QTest::newRow("crash") << "" << 70 << "failed";
    }
    void backendSearchSaysWhyThereIsNothing() {
        QFETCH(QString, code);
        QFETCH(int, exitCode);
        QFETCH(QString, problem);
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 2, 2)));
        SearchWorker worker(opts.dataDir);
        if (code.isEmpty())
            worker.answer({{"exit", exitCode}});
        else
            worker.fail(code, exitCode);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        backend.search()->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(backend.search()->problem(), problem);
        QCOMPARE(backend.totalCount(), 0);
        QVERIFY(!backend.search()->isRunning());
        backend.leaveSearch();
        QCOMPARE(backend.totalCount(), 4);
    }

    void backendSearchWithoutAnIndexOrInTheSampleLibrary() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 2, 2)));
        for (const bool demo : {false, true}) {
            opts.demo = demo;
            chitra::Backend backend(opts, nullptr);
            QTRY_COMPARE(backend.rowModel()->loadedCount(), 4);
            backend.search()->run("dogs");
            QTRY_COMPARE(backend.activeView(), QString("search"));
            QCOMPARE(backend.search()->problem(), QString(demo ? "sample-library" : "no-index"));
        }
    }

    void backendSearchShowsAtMostTheBest200() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 50, 5);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        QStringList ids;
        for (const SyncRow &row : rows)
            ids.prepend(row.id);
        worker.find(ids);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 250, kWorkerMs);
        backend.search()->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 200, kWorkerMs);
        QVERIFY(backend.search()->isCapped());
        QCOMPARE(backend.rowModel()->compositeKeyAt(0), "icloud|" + ids.first());
        // Exact matches are all shown.
        backend.search()->run("\"dogs\"");
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 250, kWorkerMs);
        QVERIFY(!backend.search()->isCapped());
    }

    // #467: what the sheet says it would do, from what the worker says is here.
    void indexJobPlansWhatItWouldDo_data() {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<bool>("index"); // there is one
        QTest::addColumn<QJsonObject>("status");
        QTest::addColumn<QVariantMap>("plan"); // of it, the parts that aren't 0 or false
        const auto status = [](const char *index, qint64 model, qint64 faceModel, const char *provider, QJsonObject more = {}) {
            more.insert("index", index);
            more.insert("missing_bytes", QJsonObject{{"model", model}, {"face_model", faceModel}});
            more.insert("provider", provider);
            return more;
        };
        const qint64 model = 755'000'000, faceModel = 39'000'000, models = 794'000'000, runtime = 380'000'000, gpu = 2'400'000'000;
        QTest::newRow("new") << "faces" << false << status("missing", model, faceModel, "cpu")
                             << QVariantMap{{"setup", true}, {"download", models}, {"gpu", "no"}};
        QTest::newRow("new, models here, GPU") << "" << false << status("missing", 0, 0, "cuda")
                                               << QVariantMap{{"setup", true}, {"gpu", "yes"}, {"gpuDownload", gpu}};
        QTest::newRow("new, GPU software here too") << "" << false << status("missing", 0, 0, "cuda", {{"gpu_runtime_downloaded", true}})
                                                    << QVariantMap{{"setup", true}, {"gpu", "yes"}};
        QTest::newRow("another version's") << "text" << true << status("mismatch", 0, 0, "cpu")
                                           << QVariantMap{{"setup", true}, {"gpu", "no"}};
        QTest::newRow("stopped before the faces") << "faces" << true << status("ok", 0, faceModel, "cpu", {{"pending", 3}})
                                                  << QVariantMap{{"setup", true}, {"download", faceModel}, {"gpu", "no"}};
        QTest::newRow("models deleted") << "text" << true << status("ok", model, faceModel, "cpu")
                                        << QVariantMap{{"setup", true}, {"download", models}, {"gpu", "no"}};
        QTest::newRow("no software, no index") << "faces" << false << QJsonObject{{"exit", 2}}
                                               << QVariantMap{{"setup", true}, {"download", models + runtime}, {"atMost", true}, {"gpu", "unknown"}, {"gpuDownload", gpu}};
        QTest::newRow("no software any more") << "faces" << true << QJsonObject{{"exit", 2}}
                                              << QVariantMap{{"setup", true}, {"download", models + runtime}, {"atMost", true}, {"gpu", "unknown"}, {"gpuDownload", gpu}};
        QTest::newRow("it failed") << "faces" << true << QJsonObject{{"code", "internal"}, {"exit", 70}} << QVariantMap{{"problem", "failed"}};
        const QJsonObject left{{"text", QJsonObject{{"waiting", 700}, {"needs_larger", 700}, {"thumbnail_only", 20}}},
                               {"faces", QJsonObject{{"waiting", 9000}, {"needs_larger", 9000}}}};
        QTest::newRow("faces") << "faces" << true << status("ok", 0, 0, "cuda", left)
                               << QVariantMap{{"gpu", "yes"}, {"gpuDownload", gpu}, {"fetch", 5000}, {"fetchBytes", 500'000'000}, {"left", 4000}};
        QTest::newRow("text") << "text" << true << status("ok", 0, 0, "cpu", left)
                              << QVariantMap{{"gpu", "no"}, {"fetch", 500}, {"left", 220}};
        QTest::newRow("here already") << "faces" << true
                                      << status("ok", 0, 0, "cpu", {{"faces", QJsonObject{{"waiting", 12}, {"needs_larger", 10}}}})
                                      << QVariantMap{{"gpu", "no"}, {"local", true}, {"fetch", 10}, {"fetchBytes", 1'000'000}};
        QTest::newRow("new photos") << "text" << true << status("ok", 0, 0, "cpu", {{"pending", 3}})
                                    << QVariantMap{{"gpu", "no"}, {"local", true}};
        QTest::newRow("nothing") << "faces" << true << status("ok", 0, 0, "cpu") << QVariantMap{{"gpu", "no"}};
    }

    void indexJobPlansWhatItWouldDo() {
        QFETCH(QString, kind);
        QFETCH(bool, index);
        QFETCH(QJsonObject, status);
        QFETCH(QVariantMap, plan);
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        if (!index)
            worker.removeIndex();
        worker.status(status);
        chitra::IndexJob job({dir.path(), dir.path(), false}, SearchWorker::program(dir.path()), [] { return true; });
        job.check(kind);
        QVERIFY(!job.plan().value("ready").toBool());
        QVERIFY(!job.start()); // it isn't known yet what that would do
        QTRY_VERIFY_WITH_TIMEOUT(job.plan().value("ready").toBool(), kWorkerMs);
        QVariantMap got = job.plan();
        QVERIFY(got.take("ready").toBool());
        for (auto it = got.begin(); it != got.end();)
            it = it->toString() == "0" || it->toString() == "false" || it->toString().isEmpty() ? got.erase(it) : std::next(it);
        QCOMPARE(QJsonObject::fromVariantMap(got), QJsonObject::fromVariantMap(plan));
        // Asked offline, so that asking downloads nothing, and that is all that ran.
        QCOMPARE(worker.asked().size(), 1);
        QVERIFY2(worker.asked().first().startsWith("status --json"), qPrintable(worker.asked().first()));
        QVERIFY(!job.isRunning());
        if (plan.contains("problem") || plan.size() == 1)
            QVERIFY(!job.start());
    }

    // #467: finding out what it would do must not download anything itself: uv is told to stay
    // offline. Without uv there is nothing to start.
    void indexJobAsksWithoutDownloading() {
        QTemporaryDir dir;
        const QByteArray oldPath = qgetenv("PATH");
        const auto restore = qScopeGuard([&] { qputenv("PATH", oldPath); });
        qputenv("PATH", dir.path().toUtf8());
        chitra::IndexJob job({dir.path(), dir.path(), false}, {"/bin/false"}, [] { return true; });
        job.check("faces");
        QTRY_COMPARE_WITH_TIMEOUT(job.plan().value("problem").toString(), QString("no-uv"), kWorkerMs);
        QVERIFY(!job.start());

        QFile uv(dir.filePath("uv"));
        QVERIFY(uv.open(QIODevice::WriteOnly));
        uv.write("#!/bin/sh\necho \"$@\" >> \"" + dir.filePath("asked").toUtf8() + "\"\nexit 2\n");
        uv.close();
        QVERIFY(uv.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        job.check("faces");
        QTRY_COMPARE_WITH_TIMEOUT(job.plan().value("gpu").toString(), QString("unknown"), kWorkerMs);
        QFile asked(dir.filePath("asked"));
        QVERIFY(asked.open(QIODevice::ReadOnly));
        const QByteArray lines = asked.readAll();
        QVERIFY2(lines.startsWith("run --offline --script ") && lines.count('\n') == 1, lines.constData());
    }

    // #467: the sheet says that the log says why. Only a program installed without the script lacks it,
    // so a copy of this one runs this test.
    void indexJobLogsAMissingScript() {
        if (QFile::exists("/usr/share/chitra/index/chitra_index.py"))
            QSKIP("the script is installed for the whole system");
        QTemporaryDir dir;
        if (!qEnvironmentVariableIsSet("CHITRA_TEST_WITHOUT_SCRIPT")) {
            const QString copy = dir.filePath("a/b/chitra_tests");
            QVERIFY(QDir().mkpath(dir.filePath("a/b")));
            QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), copy));
            QProcess test;
            auto environment = QProcessEnvironment::systemEnvironment();
            environment.insert("CHITRA_TEST_WITHOUT_SCRIPT", "1");
            environment.remove("CHITRA_INDEX_WORKER");
            test.setProcessEnvironment(environment);
            test.start(copy, {"indexJobLogsAMissingScript"});
            QVERIFY(test.waitForFinished(kWorkerMs));
            QVERIFY2(test.exitCode() == 0, test.readAllStandardOutput().constData());
            return;
        }
        chitra::IndexJob job({dir.path(), dir.path(), false}, {"/bin/false"}, [] { return true; });
        QSignalSpy logged(&job, &chitra::IndexJob::logged);
        job.check("");
        QTRY_COMPARE_WITH_TIMEOUT(job.plan().value("problem").toString(), QString("failed"), kWorkerMs);
        QCOMPARE(logged.size(), 1);
        QVERIFY(logged.at(0).at(0).toString().contains("chitra_index.py"));
    }

    // #467: it starts what the plan says, shows how far it is, and tells how it ended.
    void indexJobRunsAndSaysHowItEnded_data() {
        QTest::addColumn<QJsonArray>("lines");
        QTest::addColumn<int>("exit");
        QTest::addColumn<QString>("message");
        QTest::addColumn<bool>("failed");
        const auto fetched = [](const char *outcome, int remaining) {
            return QJsonArray{QJsonObject{{"event", "fetch_done"}, {"outcome", outcome}, {"remaining", remaining}}};
        };
        const auto error = [](const char *code) { return QJsonArray{QJsonObject{{"error", QJsonObject{{"code", code}, {"message", "m"}}}}}; };
        QTest::newRow("done") << fetched("done", 0) << 0 << "Chitra has looked at more photos" << false;
        QTest::newRow("some left") << fetched("done", 1200) << 0 << "Done. 1,200 photos are left for another time." << false;
        QTest::newRow("some failed") << QJsonArray{QJsonObject{{"event", "fetch_done"}, {"outcome", "done"}, {"remaining", 5}, {"failed", 2}}}
                                     << 0 << "Done, but 2 photos couldn’t be downloaded. You can try again later." << false;
        QTest::newRow("offline") << fetched("offline", 5) << 0
                                 << "Chitra looked at the photos on this computer, but iCloud is offline or signed out." << true;
        QTest::newRow("timed out") << fetched("timed_out", 5) << 0
                                   << "Chitra looked at the photos on this computer, but couldn’t download more." << true;
        QTest::newRow("locked") << error("locked") << 14 << "Chitra is looking at your photos in a terminal already." << true;
        QTest::newRow("no download") << error("download_failed") << 13
                                     << "Couldn’t download what search needs. Check your connection and try again." << true;
        QTest::newRow("broken") << QJsonArray{} << 3 << "Looking at your photos didn’t work. The log says why." << true;
    }

    void indexJobRunsAndSaysHowItEnded() {
        QFETCH(QJsonArray, lines);
        QFETCH(int, exit);
        QFETCH(QString, message);
        QFETCH(bool, failed);
        // Numbers are written as in the app's language, which Translator makes the default.
        const QLocale oldLocale;
        const auto restore = qScopeGuard([&] { QLocale::setDefault(oldLocale); });
        QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.status({{"index", "ok"}, {"provider", "cpu"},
                       {"faces", QJsonObject{{"waiting", 70}, {"needs_larger", 70}}}});
        lines.prepend(QJsonObject{{"event", "progress"}, {"stage", "faces"}, {"done", 1000}, {"total", 4000}, {"rate", 10.0}});
        worker.build(lines, exit);
        worker.holdBuild(true);
        bool online = false;
        chitra::IndexJob job({dir.path(), dir.path(), false}, SearchWorker::program(dir.path()), [&] { return online; });
        QSignalSpy ended(&job, &chitra::IndexJob::ended);
        job.check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(job.plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(!job.start()); // offline
        QVERIFY(!job.isRunning());
        online = true;
        QVERIFY(job.start());
        QVERIFY(!job.start()); // one at a time
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Getting search ready, looking for faces: 1,000 of 4,000"), kWorkerMs);
        QCOMPARE(job.timeLeft(), QString("About 5 minutes left in this step"));
        QCOMPARE(worker.asked().mid(1), QStringList{"index --json --fetch-thumbnails --fetch-limit 70"});
        QCOMPARE(ended.size(), 0);
        worker.holdBuild(false);
        QTRY_COMPARE_WITH_TIMEOUT(ended.size(), 1, kWorkerMs);
        QCOMPARE(ended[0][0].toString(), message);
        QCOMPARE(ended[0][1].toBool(), failed);
        QVERIFY(!job.isRunning());
        QCOMPARE(job.statusText(), QString());
    }

    // #478: offline, it looks at what is here and leaves the download out, also when iCloud comes back.
    void indexJobLooksAtLocalPhotosOffline() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.status({{"index", "ok"}, {"provider", "cpu"}, {"pending", 3},
                       {"faces", QJsonObject{{"waiting", 70}, {"needs_larger", 70}}}});
        worker.build({});
        bool online = false;
        chitra::IndexJob job({dir.path(), dir.path(), false}, SearchWorker::program(dir.path()), [&] { return online; });
        QSignalSpy ended(&job, &chitra::IndexJob::ended);
        const auto run = [&] {
            job.check("faces");
            QTRY_VERIFY_WITH_TIMEOUT(job.plan().value("ready").toBool(), kWorkerMs);
            QVERIFY(job.start());
            const bool wasOnline = std::exchange(online, true);
            QTRY_COMPARE_WITH_TIMEOUT(ended.size(), 1, kWorkerMs);
            online = wasOnline;
        };
        run();
        QCOMPARE(worker.asked().last(), QString("index --json"));
        QCOMPARE(ended[0][0].toString(), QString("Chitra looked at the photos on this computer, but iCloud is offline or signed out."));
        QCOMPARE(ended[0][1].toBool(), false); // as it said it would
        ended.clear();
        online = true;
        run();
        QCOMPARE(worker.asked().last(), QString("index --json --fetch-thumbnails --fetch-limit 70"));
        QCOMPARE(ended[0][0].toString(), QString("Chitra has looked at more photos"));
    }

    void autoIndexGoesOnUntilNothingIsLeft() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->statuses({QJsonObject{{"index", "missing"}, {"provider", "cpu"},
                                          {"missing_bytes", QJsonObject{{"model", 755'000'000}, {"face_model", 39'000'000}}}},
                              lib.status(6000, 30), lib.status(1000, 30), lib.status(0, 30), lib.status(0, 0)});
        QVERIFY(lib.startConnected());
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() >= 9 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        const QString status = "status";
        const QStringList all{status, "index --json", status, "index --json --fetch-thumbnails --fetch-limit 5000",
                              status, "index --json --fetch-thumbnails --fetch-limit 1000",
                              status, "index --json --fetch --fetch-limit 30 --make-way", status};
        QCOMPARE(lib.asked(), all);
        QCOMPARE(lib.state(), QString("idle"));
        lib.worker->makeIndex(); // as the real one has
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), all.size() + 1); // there is an index now: asked once more

        // Nothing new: the worker isn't even asked, after a sync or a start.
        QVERIFY(lib.sync());
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("idle"), kWorkerMs);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), all.size() + 1);

        // A sync brings a photo.
        lib.worker->statuses({lib.status(0, 0, 1), lib.status(0, 0)});
        QVERIFY(write(lib.dir.filePath("batch-1.sql"), syncUpsertSql(syncRows("new", QDate(2025, 1, 4), 1, 1))));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->totalCount(), 7, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() >= all.size() + 4 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked().mid(all.size() + 1), (QStringList{status, "index --json", status}));
    }

    void autoIndexKeepsStill_data() {
        QTest::addColumn<QByteArray>("setting");
        QTest::addColumn<bool>("online");
        QTest::addColumn<bool>("images");
        QTest::addColumn<bool>("plugged");
        QTest::addColumn<QStringList>("asked");
        QTest::addColumn<QString>("state");
        const QStringList localOnly{"status", "index --json", "status"};
        QTest::newRow("manual") << QByteArray("manual") << true << true << true << QStringList() << "off";
        QTest::newRow("on battery") << QByteArray("auto") << true << true << false << QStringList() << "battery";
        QTest::newRow("no photo is here yet") << QByteArray("auto") << true << false << true << QStringList() << "idle";
        QTest::newRow("local: no photos are downloaded") << QByteArray("local") << true << true << true << localOnly << "idle";
        QTest::newRow("offline: neither") << QByteArray("auto") << false << true << true << localOnly << "idle";
    }
    void autoIndexKeepsStill() {
        QFETCH(QByteArray, setting);
        QFETCH(bool, online);
        QFETCH(bool, images);
        QFETCH(bool, plugged);
        QFETCH(QStringList, asked);
        QFETCH(QString, state);
        AutoIndexed lib;
        QVERIFY(lib.init(online, images) && lib.plugIn(plugged));
        QVERIFY(writeConfig(lib.opts, "[search]\nindex = \"" + setting + "\"\n"));
        lib.worker->statuses({lib.status(70, 30, 3), lib.status(70, 30)});
        lib.start();
        if (online)
            QVERIFY(lib.sync());
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), asked, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), state, kWorkerMs);
        if (online)
            QVERIFY(lib.sync());
        QCOMPARE(lib.asked(), asked);
        if (state != "battery")
            return;
        // The user can have it all the same, and the next sync finds the computer plugged in.
        lib.worker->status(lib.status(0, 0));
        lib.backend->autoIndex()->resume();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 1, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("idle"), kWorkerMs);
    }

    // Nothing waits, so iCloud has nothing to add: the worker isn't asked again once it is connected.
    void autoIndexAsksOnceWhenNothingWaits() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        lib.opts.autoStartICloud = true;
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 1);
    }

    // A photo here that couldn't be read does wait: it gets another try then.
    void autoIndexTriesUnreadPhotosAgainOnceConnected() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0, 1));
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 3 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        lib.opts.autoStartICloud = true;
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), (QStringList{"status", "index --json", "status", "status", "index --json", "status"}), kWorkerMs);
    }

    void autoIndexGoesOnOnceICloudIsThere() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 0));
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        lib.start(); // still offline: known
        QTRY_VERIFY_WITH_TIMEOUT(lib.state() == "idle" && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked().size(), 1);
        lib.worker->statuses({lib.status(70, 0), lib.status(0, 0)});
        lib.opts.autoStartICloud = true;
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().contains("index --json --fetch-thumbnails --fetch-limit 70"), kWorkerMs);
    }

    void autoIndexStopsUntilTheNextStart() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->holdBuild(true);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
        QCOMPARE(lib.state(), QString("working"));
        QVERIFY(lib.backend->autoIndex()->isIntroducing());
        lib.backend->autoIndex()->stop();
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("stopped"), kWorkerMs);
        QVERIFY(!lib.backend->autoIndex()->isIntroducing());
        QCOMPARE(lib.worker->stopped(), 1);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 2);

        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 4, kWorkerMs);
        QCOMPARE(lib.state(), QString("working"));
        QVERIFY(!lib.backend->autoIndex()->isIntroducing()); // said once
        // Turned off meanwhile.
        lib.backend->setSetting("search.index", "manual");
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("off"), kWorkerMs);
        QCOMPARE(lib.worker->stopped(), 2);
        QVERIFY(!lib.backend->isIndexRunning());
    }

    void autoIndexFailsOncePerStart_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("failure");
        QTest::newRow("no network for the models") << "download_failed" << "Couldn’t download what search needs. Check your connection and try again.";
        QTest::newRow("worker error") << "internal" << "Looking at your photos didn’t work. The log says why.";
    }
    void autoIndexFailsOncePerStart() {
        QFETCH(QString, code);
        QFETCH(QString, failure);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->build({QJsonObject{{"error", QJsonObject{{"code", code}, {"message", "as the test asked"}}}}}, 1);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("failed"), kWorkerMs);
        QCOMPARE(lib.backend->autoIndex()->failure(), failure);
        QCOMPARE(lib.backend->errorMessage(), QString()); // nobody asked for it: not over the photos
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 2);
        // Asked to try again.
        lib.worker->build({});
        lib.worker->statuses({lib.status(0, 0, 3), lib.status(0, 0)});
        lib.backend->autoIndex()->resume();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 5, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("idle"), kWorkerMs);
    }

    // Downloads that don't help (iCloud has no larger image, or the cache dropped it unread) aren't
    // repeated: neither in a row nor after every sync. But at the next start, and after a while.
    void autoIndexGivesUpOnWhatDoesNotHelp() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 30));
        // Of the first thumbnails some helped, although as many photos wait as before.
        lib.worker->builds({{lib.fetched(5)}, {lib.fetched(0)}});
        QVERIFY(lib.startConnected());
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 7, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked().filter("--fetch-thumbnails").size(), 2);
        QCOMPARE(lib.asked().filter("--fetch ").size(), 1);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("downloads"));
        const int asked = lib.asked().size();
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), asked);
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), asked + 1);
        QCOMPARE(lib.asked().filter("fetch").size(), 3);
        // What was remembered isn't that all is done.
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().filter("fetch").size(), 5, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        // Asked to try again.
        lib.backend->autoIndex()->resume();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().filter("fetch").size(), 7, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
    }

    // The app can stay open for days.
    void autoIndexTriesDownloadsAgainLater() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->statuses({lib.status(70, 0), lib.status(70, 0), lib.status(0, 0)});
        lib.worker->build({lib.fetched(0)});
        lib.opts.indexDownloadsAgainMs = 0; // it is later at once
        QVERIFY(lib.startConnected());
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 5, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked().filter("fetch").size(), 2);
    }

    // A dropped connection says nothing about the photos: the next sync goes on.
    void autoIndexGoesOnAfterADroppedConnection_data() {
        QTest::addColumn<QByteArray>("outcome");
        for (const char *outcome : {"offline", "timed_out", "app_not_running"})
            QTest::newRow(outcome) << QByteArray(outcome);
    }
    void autoIndexGoesOnAfterADroppedConnection() {
        QFETCH(QByteArray, outcome);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.asked().isEmpty() && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QVERIFY(lib.sync()); // nothing else will make it look
        lib.worker->status(lib.status(70, 0));
        lib.worker->builds({{lib.fetched(0, outcome.constData())}, {lib.fetched(70)}});
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().filter("fetch").size(), 1);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("offline"));
        lib.worker->statuses({lib.status(70, 0), lib.status(0, 0)});
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().filter("fetch").size(), 2);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString());
    }

    // Photos that arrive while those here are looked at aren't left for another change to bring up.
    void autoIndexSeesWhatArrivesMeanwhile() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        lib.worker->makeIndex();
        lib.worker->statuses({lib.status(0, 0, 3), lib.status(0, 0, 1)}); // the last one can't be read
        lib.worker->holdBuild(true);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        lib.worker->holdBuild(false);
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 5, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked(), (QStringList{"status", "index --json", "status", "index --json", "status"}));
    }

    // Stop counts although the run was done before it noticed.
    void autoIndexStopsAlsoWhenTheStepIsDone() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 0, 3));
        lib.worker->holdBuild(true);
        lib.worker->finishesOnStop();
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
        lib.backend->autoIndex()->stop();
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->isIndexRunning(), kWorkerMs);
        QCOMPARE(lib.worker->stopped(), 1);
        QCOMPARE(lib.state(), QString("stopped"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 2);
    }

    // It was asked what there is to do when the library went: nothing of it may start afterwards.
    void autoIndexForgetsARemovedLibrary() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->hold(true);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 1, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        lib.backend->signOut(true);
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("needs_login"), kWorkerMs);
        QVERIFY(!lib.backend->autoIndex()->isBusy());
        QVERIFY(lib.backend->indexJob()->plan().isEmpty());
        lib.worker->hold(false);
        QVERIFY(QTest::qWaitFor([&] { return !lib.backend->isIndexRunning(); }));
        QCOMPARE(lib.asked().size(), 1);
        QCOMPARE(lib.state(), QString("idle"));
    }

    // A search that finds no index asks for another look, not for work on battery.
    void autoIndexDoubtsButNotOnBattery() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        lib.worker->statuses({lib.status(0, 0, 3), lib.status(0, 0)});
        QVERIFY(lib.plugIn(false));
        lib.backend->autoIndex()->doubt();
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("battery"), kWorkerMs);
        QCOMPARE(lib.asked().size(), 1);
        QVERIFY(lib.plugIn(true));
        QVERIFY(lib.sync()); // the doubt wasn't forgotten
        QCOMPARE(lib.asked().size(), 4);
    }

    void autoIndexStopsWhenUnplugged_data() {
        QTest::addColumn<bool>("wanted");
        QTest::newRow("by itself") << false;
        QTest::newRow("the user wants it") << true;
    }
    void autoIndexStopsWhenUnplugged() {
        QFETCH(bool, wanted);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->hold(true); // plugged in when it looked…
        lib.worker->holdBuild(true);
        QVERIFY(lib.plugIn(!wanted));
        lib.start();
        if (wanted) {
            QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("battery"), kWorkerMs);
            lib.backend->autoIndex()->resume();
        }
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 1, kWorkerMs);
        QVERIFY(lib.plugIn(false)); // …and not once it works
        lib.worker->hold(false);
        if (wanted) {
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
            lib.worker->holdBuild(false);
            QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->isIndexRunning(), kWorkerMs);
            QCOMPARE(lib.worker->stopped(), 0);
            return;
        }
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("battery"), kWorkerMs);
        QVERIFY(!lib.backend->isIndexRunning());
        QCOMPARE(lib.backend->noticeMessage(), QString()); // nobody stopped it
        // Plugged in again.
        lib.worker->holdBuild(false);
        lib.worker->status(lib.status(0, 0));
        QVERIFY(lib.plugIn(true) && lib.sync());
        QCOMPARE(lib.state(), QString("idle"));
    }

    // The sheet's plan is left alone while it is open, and its run too; what is left is done after either.
    void autoIndexGoesOnAfterTheSheet_data() {
        QTest::addColumn<QString>("sheet");
        QTest::newRow("closed") << "closed";
        QTest::newRow("its run is done") << "done";
        QTest::newRow("its run was stopped") << "stopped";
    }
    void autoIndexGoesOnAfterTheSheet() {
        QFETCH(QString, sheet);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->statuses({lib.status(0, 0), lib.status(70, 0), lib.status(0, 0)});
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        chitra::IndexJob *job = lib.backend->indexJob();
        job->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        QVERIFY(lib.sync());
        QCOMPARE(job->kind(), QString("faces"));
        QCOMPARE(job->plan().value("fetch").toInt(), 70);
        QCOMPARE(lib.asked().size(), 2);
        if (sheet == "closed") {
            job->cancelCheck();
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 3, kWorkerMs);
        } else {
            lib.worker->holdBuild(true);
            QVERIFY(job->start());
            job->cancelCheck(); // Start closes it
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 3, kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
            QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("checking"));
            if (sheet == "stopped") {
                job->stop();
                QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("stopped"), kWorkerMs);
                QVERIFY(lib.sync()); // Stop holds
                QCOMPARE(lib.asked().size(), 3);
                return;
            }
            lib.worker->holdBuild(false);
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 4, kWorkerMs);
        }
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString());
    }

    // A larger image the user opened is looked at too, if a photo waits for one.
    void autoIndexSeesWhatTheUserOpened() {
        AutoIndexed lib;
        QVERIFY(lib.init() && writeConfig(lib.opts, "[search]\nindex = \"local\"\n"));
        lib.worker->makeIndex();
        // Read from its thumbnail so far.
        const auto read = [](int thumbnailOnly, int largerHere) {
            return QJsonObject{{"index", "ok"}, {"provider", "cpu"},
                               {"text", QJsonObject{{"read", 9}, {"thumbnail_only", thumbnailOnly}, {"larger_here", largerHere}}}};
        };
        lib.worker->statuses({read(1, 0), read(1, 1), read(0, 0)});
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("setting"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 1);
        const auto open = [&](const QByteArray &key) {
            return execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                           "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('" + key + "', 'display', 'display/" + key + "');");
        };
        QVERIFY(open("a") && lib.sync());
        QCOMPARE(lib.asked(), (QStringList{"status", "status", "index --json", "status"}));
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString()); // none waits now
        QVERIFY(open("b") && lib.sync());
        QCOMPARE(lib.asked().size(), 4);
    }

    // Nothing was left to do at the start; a run of the sheet that the user stops holds all the same.
    void autoIndexSeesTheSheetStoppedAfterAQuietStart() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 1);
        lib.worker->status(lib.status(70, 0, 3));
        lib.worker->holdBuild(true);
        chitra::IndexJob *job = lib.backend->indexJob();
        job->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(job->start());
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 3, kWorkerMs);
        job->cancelCheck();
        job->stop();
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("stopped"), kWorkerMs);
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 3);
    }

    // Stop and a changed setting while the run is still ending: Stop counts, whichever came first.
    void autoIndexStopCountsWhileTheSettingChanges_data() {
        QTest::addColumn<bool>("stopFirst");
        QTest::addColumn<QString>("setting");
        QTest::addColumn<QString>("state");
        QTest::newRow("the setting, then Stop") << false << "local" << "stopped";
        QTest::newRow("Stop, then the setting") << true << "local" << "stopped";
        QTest::newRow("turned off, then Stop") << false << "manual" << "off";
        QTest::newRow("Stop, then turned off") << true << "manual" << "off";
    }
    void autoIndexStopCountsWhileTheSettingChanges() {
        QFETCH(bool, stopFirst);
        QFETCH(QString, setting);
        QFETCH(QString, state);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->holdBuild(true);
        lib.worker->holdStop(true);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
        if (stopFirst)
            lib.backend->autoIndex()->stop();
        lib.backend->setSetting("search.index", setting);
        if (!stopFirst)
            lib.backend->autoIndex()->stop();
        QVERIFY(lib.backend->isIndexRunning());
        lib.worker->holdStop(false);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->isIndexRunning(), kWorkerMs);
        QCOMPARE(lib.state(), state);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 2);
    }

    // What was remembered with downloads turned off, or offline, isn't why it waits once they could run.
    void autoIndexSaysThereIsNoRoom_data() {
        QTest::addColumn<bool>("offline");
        QTest::newRow("downloads were turned off") << false;
        QTest::newRow("iCloud was offline") << true;
    }
    void autoIndexSaysThereIsNoRoom() {
        QFETCH(bool, offline);
        AutoIndexed lib;
        QVERIFY(lib.init(!offline) && writeConfig(lib.opts, QByteArray("[cache]\nlimit_gb = 2\n") + (offline ? "" : "[search]\nindex = \"local\"\n")));
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                        "VALUES ('big', 'original', 'originals/big', 2140000000, 1790000000000);"));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 30));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->autoIndex()->waitingFor(), QString(offline ? "offline" : "setting"), kWorkerMs);
        if (offline) {
            lib.opts.autoStartICloud = true;
            lib.start();
        } else {
            QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
            lib.backend->setSetting("search.index", "auto");
        }
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->autoIndex()->waitingFor(), QString("room"), kWorkerMs);
    }

    // "Continue" on battery counts also while it looks again by itself, as after a sync.
    void autoIndexContinuesWhileItLooks() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0, 3));
        QVERIFY(lib.plugIn(false));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("battery"), kWorkerMs);
        lib.backend->autoIndex()->consider();
        QVERIFY(lib.backend->autoIndex()->isBusy()); // what it sees arrives with the next event
        lib.backend->autoIndex()->resume();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().filter("index").size(), 1, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->isIndexRunning(), kWorkerMs);
        QCOMPARE(lib.worker->stopped(), 0);
    }

    // While iCloud can't be reached there is nothing to ask the worker at each start: what waits, and for
    // what, is known.
    void autoIndexRemembersThatItWaitsForICloud() {
        AutoIndexed lib;
        QVERIFY(lib.init() && write(lib.dir.filePath("unreachable"), ""));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 0));
        for (int start = 0; start < 3; ++start) {
            lib.start();
            QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("offline"), kWorkerMs);
            QTRY_COMPARE_WITH_TIMEOUT(lib.backend->totalCount(), 6, kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy() && lib.backend->autoIndex()->waitingFor() == "offline", kWorkerMs);
            QCOMPARE(lib.asked().size(), 1);
        }
    }

    // A run that goes on where another was stopped counts what that one did.
    void autoIndexCountsTheWholeLibrary() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        QJsonObject status = lib.status(0, 0, 3'344);
        status["indexed"] = 61'158;
        lib.worker->status(status);
        lib.worker->build({QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 100}, {"total", 3'344}, {"rate", 20.0}}});
        lib.worker->holdBuild(true);
        lib.start();
        const QLocale here;
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->isIndexRunning() ? lib.backend->indexJob()->statusText() : QString(),
                                  QString("Getting search ready: %1 of %2").arg(here.toString(61'258), here.toString(64'502)), kWorkerMs);
        QVERIFY(lib.backend->indexJob()->timeLeft().contains('3')); // of what is left: 162 s
    }

    // On a computer without any photo, neither a sync nor the previews have to end first: they may be off.
    void autoIndexStartsWithTheFirstImage() {
        AutoIndexed lib;
        QVERIFY(lib.init(true, false) && write(lib.dir.filePath("has-thumbs"), ""));
        QVERIFY(writeConfig(lib.opts, "[cache]\nprepare_previews = false\n"));
        lib.worker->statuses({lib.status(0, 0, 1), lib.status(0, 0)});
        lib.start();
        chitra::SingleInstance instance; // not on the bus
        lib.backend->serve(&instance);
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->totalCount(), 6, kWorkerMs);
        QVERIFY(lib.sync());
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("photos"));
        QCOMPARE(lib.asked(), QStringList());
        emit instance.downloadRequested("icloud", "s-0000-000", "thumb", ":1.9", [](const QString &) {});
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().contains("index --json"), kWorkerMs);
    }

    // Being able to download is enough, also while no sync may follow.
    void autoIndexGoesOnWhileUpdatesArePaused() {
        AutoIndexed lib;
        QVERIFY(lib.init() && write(lib.dir.filePath("signed-out"), ""));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 0));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("needs_login"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("offline"));
        lib.backend->setSyncPaused(true);

        lib.worker->statuses({lib.status(70, 0), lib.status(0, 0)});
        lib.backend->signIn("qa@example.com", "secret");
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().filter("fetch").size(), 1, kWorkerMs);
    }

    // Thumbnails take the room of the larger images until they have their share of the cache.
    void autoIndexThumbnailsLeaveRoomForWhatWasOpened_data() {
        QTest::addColumn<qint64>("thumbs");
        QTest::addColumn<qint64>("opened");
        QTest::addColumn<QString>("asked"); // a limit of 2 GiB: 1.61 GB for thumbnails
        QTest::newRow("an empty cache") << qint64(0) << qint64(0) << "--fetch-limit 5000";
        QTest::newRow("some room") << qint64(0) << qint64(1'947'483'648) << "--fetch-limit 2000";
        QTest::newRow("no room") << qint64(0) << qint64(2'140'000'000) << "";
        QTest::newRow("they have their share") << qint64(1'700'000'000) << qint64(530'000'000) << "--fetch-limit 5000";
    }
    void autoIndexThumbnailsLeaveRoomForWhatWasOpened() {
        QFETCH(qint64, thumbs);
        QFETCH(qint64, opened);
        QFETCH(QString, asked);
        AutoIndexed lib;
        QVERIFY(lib.init() && writeConfig(lib.opts, "[cache]\nlimit_gb = 2\n"));
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) VALUES "
                        "('big', 'original', 'originals/big', " + QByteArray::number(opened) + ", 1790000000000), "
                        "('thumbs', 'thumb', 'thumbs/all', " + QByteArray::number(thumbs) + ", 1790000000000);"));
        lib.worker->makeIndex();
        lib.worker->statuses({lib.status(9000, 0), lib.status(0, 0)});
        QVERIFY(lib.startConnected());
        QTRY_VERIFY_WITH_TIMEOUT(!lib.asked().isEmpty() && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        const QStringList fetched = lib.asked().filter("--fetch-thumbnails");
        QCOMPARE(fetched.size(), asked.isEmpty() ? 0 : 1);
        QVERIFY2(asked.isEmpty() || fetched.first().endsWith(asked), qPrintable(fetched.join('\n')));
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), asked.isEmpty() ? QString("room") : QString());
    }

    // Larger images are only downloaded where what the user opened leaves them room.
    void autoIndexLeavesRoomForWhatWasOpened_data() {
        QTest::addColumn<QByteArray>("tier");
        QTest::addColumn<QByteArray>("lastOpened");
        QTest::addColumn<int>("downloads");
        QTest::newRow("opened by the user") << QByteArray("original") << QByteArray("1790000000000") << 0;
        QTest::newRow("downloaded for the index") << QByteArray("original") << QByteArray("1790000000") << 1;
        QTest::newRow("downloaded to make previews of") << QByteArray("preview_source") << QByteArray("1790000000000") << 0;
    }
    void autoIndexLeavesRoomForWhatWasOpened() {
        QFETCH(QByteArray, tier);
        QFETCH(QByteArray, lastOpened);
        QFETCH(int, downloads);
        AutoIndexed lib;
        QVERIFY(lib.init() && writeConfig(lib.opts, "[cache]\nlimit_gb = 2\n"));
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                        "VALUES ('big', '" + tier + "', 'originals/big', 2000000000, " + lastOpened + ");"));
        lib.worker->makeIndex();
        lib.worker->statuses({lib.status(0, 30), lib.status(0, 0)});
        QVERIFY(lib.startConnected());
        QTRY_COMPARE_WITH_TIMEOUT(lib.worker->asked().size(), 1 + 2 * downloads, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.worker->asked().filter("--fetch ").size(), downloads);
    }

    void batteryIsThisComputers_data() {
        QTest::addColumn<QList<QByteArrayList>>("supplies"); // type, online, status, scope
        QTest::addColumn<bool>("battery");
        using S = QList<QByteArrayList>;
        QTest::newRow("a desktop") << S{} << false;
        QTest::newRow("a desktop with a wireless mouse") << S{{"Battery", "1", "Discharging", "Device"}} << false;
        QTest::newRow("unplugged") << S{{"Mains", "0", "", ""}, {"Battery", "", "Discharging", "System"}} << true;
        QTest::newRow("plugged in") << S{{"Mains", "1", "", ""}, {"Battery", "", "Charging", ""}} << false;
        QTest::newRow("by USB-C, with a weak charger") << S{{"Mains", "0", "", ""}, {"USB", "1", "", ""}, {"Battery", "", "Discharging", ""}} << false;
        QTest::newRow("full") << S{{"Mains", "1", "", ""}, {"Battery", "", "Full", ""}} << false;
    }
    void batteryIsThisComputers() {
        QFETCH(QList<QByteArrayList>, supplies);
        QFETCH(bool, battery);
        QTemporaryDir dir;
        for (qsizetype i = 0; i < supplies.size(); ++i) {
            const QDir supply(dir.filePath(QString::number(i)));
            QVERIFY(supply.mkpath("."));
            static constexpr const char *kFiles[] = {"type", "online", "status", "scope"};
            for (qsizetype f = 0; f < 4; ++f) {
                if (!supplies[i][f].isEmpty())
                    QVERIFY(write(supply.filePath(kFiles[f]), supplies[i][f] + '\n'));
            }
        }
        QCOMPARE(chitra::AutoIndex::onBattery(dir.path()), battery);
        QCOMPARE(chitra::AutoIndex::onBattery(dir.filePath("none")), false);
    }

    // An image downloaded for the index leaves a full cache before anything the user opened; one they
    // opened since stays theirs. `chitra export` keeps what it downloads like any other.
    void imagesForTheIndexMakeWay() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir) && QDir().mkpath(opts.cacheDir + "/display"));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 9, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto file = [&](int i) { return opts.cacheDir + "/display/" + rows[i].id + ".jpg"; };
        opts.syncExecutable = dir.filePath("fake-sync");
        opts.autoStartICloud = true;
        QVERIFY(write(opts.syncExecutable, "#!/usr/bin/env python3\n"
            "import json, os, sqlite3, sys, time\n"
            "def emit(o): print(json.dumps(o), flush=True)\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello': emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume': emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com'})\n"
            "    elif cmd == 'fetch_assets' and msg['tier'] == 'display':\n"
            "        for asset in msg['asset_ids']:\n"
            "            while os.path.exists(sys.argv[0] + '-waits'): time.sleep(0.01)\n"
            "            rel = 'display/' + asset + '.jpg'\n"
            "            path = '" + opts.cacheDir.toUtf8() + "/' + rel\n"
            "            new = not os.path.exists(path)\n" // what is here isn't fetched again
            "            open(path, 'w').write('x' * 100)\n"
            "            db = sqlite3.connect('" + dbPath.toUtf8() + "', timeout=30)\n"
            "            with db:\n"
            "                if new: db.execute('INSERT OR REPLACE INTO cache_entries VALUES (?, ?, ?, 100, 0)',\n"
            "                                   ('icloud|' + asset, 'display', rel))\n"
            "                db.execute('UPDATE cache_entries SET last_access_epoch_ms = ? WHERE cache_key = ?',\n"
            "                           (int(time.time() * 1000), 'icloud|' + asset))\n"
            "            db.close()\n"
            "            emit({'event': 'asset_ready', 'asset_id': asset, 'tier': 'display', 'cache_key': 'icloud|' + asset, 'rel_path': rel})\n"
            "    elif cmd == 'shutdown': break\n"));
        QVERIFY(QFile::setPermissions(opts.syncExecutable, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        chitra::Backend backend(opts, nullptr);
        chitra::SingleInstance instance; // not on the bus
        backend.serve(&instance);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
        const auto download = [&](int i, const QString &tier) {
            QStringList answers;
            emit instance.downloadRequested("icloud", rows[i].id, tier, ":1.9", [&](const QString &error) { answers << error; });
            return QTest::qWaitFor([&] { return !answers.isEmpty(); }, kWorkerMs) && answers == QStringList{QString()};
        };
        QVERIFY(download(0, "display"));
        QVERIFY(download(1, "index"));
        QVERIFY(download(2, "index"));
        QVERIFY(download(3, "display"));
        const auto times = [&] {
            QVector<qint64> out;
            for (int i = 0; i < 4; ++i)
                out << scalarInt(dbPath, "SELECT last_access_epoch_ms FROM cache_entries WHERE cache_key = 'icloud|" + rows[i].id.toUtf8() + "';");
            return out;
        };
        QTRY_VERIFY(times()[1] < 100'000'000'000 && times()[2] < 100'000'000'000);
        QVERIFY(times()[0] > 100'000'000'000 && times()[3] > 100'000'000'000);
        QVERIFY(!backend.cacheManager()->lookupPath("icloud|" + rows[2].id, chitra::CacheTier::Display).isEmpty()); // the user opens it
        backend.cacheManager()->setOriginalsBudgetBytes(300);
        QCOMPARE(backend.cacheManager()->enforceOriginalsBudget(), 1);
        QVERIFY(!QFile::exists(file(1)));
        for (int i : {0, 2, 3})
            QVERIFY(QFile::exists(file(i)));

        // Stopped while two are on their way, and the user opens the second: only the first makes way.
        const auto lastUsed = [&](int i) {
            return scalarInt(dbPath, "SELECT last_access_epoch_ms FROM cache_entries WHERE cache_key = 'icloud|" + rows[i].id.toUtf8() + "';");
        };
        QVERIFY(write(opts.syncExecutable + "-waits", ""));
        for (int i : {4, 5})
            emit instance.downloadRequested("icloud", rows[i].id, "index", ":1.9", [](const QString &) {});
        emit instance.callerGone(":1.9");
        backend.openViewerForKeys({"icloud|" + rows[5].id});
        QVERIFY(backend.viewerOpen());
        backend.closeViewer();
        QVERIFY(QFile::remove(opts.syncExecutable + "-waits"));
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(file(4)) && QFile::exists(file(5)), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(lastUsed(4) > 0 && lastUsed(4) < 100'000'000'000, kWorkerMs);
        QVERIFY(download(0, "display")); // everything before it has arrived
        QVERIFY(lastUsed(5) > 100'000'000'000);

        // The other way round: the user's request is on its way, or done, when the index asks for the same.
        QVERIFY(download(7, "display"));
        QVERIFY(write(opts.syncExecutable + "-waits", ""));
        backend.openViewerForKeys({"icloud|" + rows[6].id});
        QVERIFY(backend.viewerOpen());
        backend.closeViewer();
        for (int i : {6, 7, 8})
            emit instance.downloadRequested("icloud", rows[i].id, "index", ":1.9", [](const QString &) {});
        QVERIFY(QFile::remove(opts.syncExecutable + "-waits"));
        QTRY_VERIFY_WITH_TIMEOUT(lastUsed(8) > 0 && lastUsed(8) < 100'000'000'000, kWorkerMs); // the last to arrive
        QVERIFY(lastUsed(6) > 100'000'000'000);
        QVERIFY(lastUsed(7) > 100'000'000'000);

        // Opened between its arrival and this.
        QVERIFY(execSql(dbPath, "UPDATE cache_entries SET last_access_epoch_ms = 1790000000500 WHERE cache_key = 'icloud|" + rows[5].id.toUtf8() + "';"));
        chitra::AutoIndex::yieldImage(dbPath, "icloud", rows[5].id, 1'790'000'000'000, 1'790'000'000'499);
        QCOMPARE(lastUsed(5), 1'790'000'000'500);
        chitra::AutoIndex::yieldImage(dbPath, "icloud", rows[5].id, 1'790'000'000'000, 1'790'000'000'500);
        QCOMPARE(lastUsed(5), 1'790'000'000);
    }

    // #467: a removal of the library waits until the run is gone, which could make its files anew.
    void indexJobIsGoneBeforeTheLibraryIs_data() {
        QTest::addColumn<QString>("state");
        QTest::addColumn<QByteArray>("command");
        QTest::addColumn<bool>("quit");
        QTest::addColumn<bool>("stops");
        QTest::newRow("another account's") << "account_mismatch" << QByteArray("clear_library") << false << true;
        QTest::newRow("sign out and remove") << "authenticated" << QByteArray("sign_out") << false << true;
        QTest::newRow("quitting meanwhile") << "authenticated" << QByteArray("sign_out") << true << true;
        QTest::newRow("quitting, but it hangs") << "authenticated" << QByteArray("sign_out") << true << false;
    }

    void indexJobIsGoneBeforeTheLibraryIs() {
        QFETCH(QString, state);
        QFETCH(QByteArray, command);
        QFETCH(bool, quit);
        QFETCH(bool, stops);
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        opts.program = SearchWorker::program(opts.dataDir);
        if (!stops) { // the worker of a program, as in the app: both have to go
            QVERIFY(write(dir.filePath("program.py"), "import signal, subprocess, sys\n"
                "worker = subprocess.Popen(sys.argv[1:], start_new_session=True)\n"
                "signal.signal(signal.SIGTERM, lambda *_: worker.terminate())\n"
                "worker.wait()\n"));
            opts.program = QStringList{"python3", dir.filePath("program.py")} + opts.program;
        }
        opts.autoStartICloud = true;
        opts.syncExecutable = dir.filePath("sidecar.py");
        QVERIFY(write(opts.syncExecutable, "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    pid = Path('" + QDir(opts.dataDir).filePath("build-pid").toUtf8() + "')\n"
            "    stat = Path('/proc', pid.read_text(), 'stat') if pid.exists() else pid\n"
            "    runs = stat.exists() and stat.read_text().rsplit(')')[-1].split()[0] != 'Z'\n"
            "    said = msg['cmd'] + (' while the build runs' if runs and msg['cmd'] != 'auth_resume' else '')\n"
            "    with Path(sys.argv[0]).with_name('commands').open('a') as log: log.write(said + '\\n')\n"
            "    if msg['cmd'] == 'hello': print(json.dumps({'event': 'hello', 'id': msg.get('id'), 'ok': True, 'protocol': 15}), flush=True)\n"
            "    if msg['cmd'] == 'auth_resume': print(json.dumps({'event': 'auth_state', 'state': '" + state.toUtf8() + "', 'apple_id': 'qa@example.com'}), flush=True)\n"
            "    if msg['cmd'] == 'shutdown': break\n"));
        QVERIFY(QFile::setPermissions(opts.syncExecutable, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 3, 2)));
        SearchWorker worker(opts.dataDir);
        worker.status({{"index", "missing"}, {"provider", "cpu"}});
        worker.build({});
        worker.holdBuild(true);
        worker.holdStop(true);
        const auto sent = [&](const QByteArray &what) {
            QFile log(dir.filePath("commands"));
            return log.open(QIODevice::ReadOnly) ? int(log.readAll().split('\n').count(what)) : 0;
        };
        auto owner = std::make_unique<chitra::Backend>(opts, nullptr);
        chitra::Backend &backend = *owner;
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), state, kWorkerMs);
        chitra::IndexJob *job = backend.indexJob();
        job->check("");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(job->start());
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 2, kWorkerMs);

        state == "authenticated" ? backend.signOut(true) : backend.clearLibrary();
        QVERIFY(backend.isIndexRunning());
        QVERIFY(!job->start());
        backend.retryAuth(); // it answers this after anything it was sent before
        QTRY_COMPARE_WITH_TIMEOUT(sent("auth_resume"), 2, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), state, kWorkerMs);
        QCOMPARE(sent(command), 0);
        if (quit) { // what was asked for isn't forgotten
            std::thread later;
            if (stops) {
                later = std::thread([&] {
                    QThread::msleep(300); // the time to do it too early
                    worker.holdStop(false);
                });
            }
            owner.reset();
            if (later.joinable())
                later.join();
            QCOMPARE(sent(command + " while the build runs"), 0);
            QCOMPARE(sent(command), 1);
            QCOMPARE(worker.stopped(), stops ? 1 : 0);
            return;
        }
        worker.holdStop(false);
        QTRY_COMPARE_WITH_TIMEOUT(sent(command), 1, kWorkerMs);
        QCOMPARE(worker.stopped(), 1);
        QVERIFY(!backend.isIndexRunning());
        QCOMPARE(backend.authState(), QString("clearing_library"));
        QVERIFY(!job->start()); // nor while it is being removed
        QVERIFY(!backend.isIndexRunning());
    }

    // #467: a search that runs when the build ends may have read the index before: it runs again.
    void indexJobHasTheRunningSearchRunAgain() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        opts.program = SearchWorker::program(opts.dataDir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 2);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        worker.find({});
        worker.status({{"index", "ok"}, {"provider", "cpu"}, {"pending", 3}});
        worker.build({});
        worker.holdBuild(true);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 4, kWorkerMs);
        backend.indexJob()->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(backend.indexJob()->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(backend.indexJob()->start());
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 2, kWorkerMs);
        worker.hold(true);
        backend.search()->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 3, kWorkerMs); // it will answer: nothing
        worker.find({rows[1].id});
        worker.holdBuild(false);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.isIndexRunning(), kWorkerMs);
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 1, kWorkerMs);
        QCOMPARE(backend.rowModel()->compositeKeyAt(0), "icloud|" + rows[1].id);
        QCOMPARE(worker.asked().size(), 4);
    }

    // #467: a run that ends while one of the people is looked at: Esc comes back to the new numbers.
    void indexJobHasPeopleCountedAgain() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        opts.program = SearchWorker::program(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 1}});
        worker.find({rows[0].id});
        worker.status({{"index", "ok"}, {"provider", "cpu"}, {"pending", 3}});
        worker.build({});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 4, kWorkerMs);
        const auto photos = [&] { return backend.people()->people().first().toMap()["photos"].toInt(); };
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        QCOMPARE(photos(), 1);
        backend.openPerson("p1", "Ben");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        worker.people({{"p1", 3}});
        backend.indexJob()->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(backend.indexJob()->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(backend.indexJob()->start());
        QTRY_VERIFY_WITH_TIMEOUT(!backend.isIndexRunning(), kWorkerMs);
        QCOMPARE(backend.activeView(), QString("search")); // it had photos already
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("people"));
        QTRY_COMPARE_WITH_TIMEOUT(photos(), 3, kWorkerMs);
    }

    // #467: the whole way, with the real `chitra index` in between: Stop reaches the worker, and so
    // does closing the app. Removing the library stops it too.
    // What an index run that ends asks of a search meanwhile (runAgain) is about that search alone.
    void backendSearchRunsAgainOnlyForItself() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 3, 2);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        worker.find({rows[1].id});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 6, kWorkerMs);
        chitra::SearchController *search = backend.search();
        const auto asked = [&](const char *text) {
            const QString argument = QStringLiteral("--text=") + QLatin1String(text);
            return int(worker.asked().filter(argument).size());
        };
        const auto again = [&] { connect(search, &chitra::SearchController::found, search, [&] { search->runAgain(); }, Qt::SingleShotConnection); };

        // Found, and its photos being read: once more after that.
        again();
        search->run("first");
        QTRY_COMPARE_WITH_TIMEOUT(asked("first"), 2, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QCOMPARE(backend.activeView(), QString("search"));

        // Ended by the user: neither that one nor what was there before.
        worker.hold(true);
        search->run("second");
        QTRY_COMPARE_WITH_TIMEOUT(asked("second"), 1, kWorkerMs);
        search->runAgain();
        search->cancel();
        QCoreApplication::sendPostedEvents(search);
        QVERIFY(!search->isRunning());
        search->run("second");
        QTRY_COMPARE_WITH_TIMEOUT(asked("second"), 2, kWorkerMs);
        search->runAgain();
        backend.setView("all");
        QCoreApplication::sendPostedEvents(search);
        QVERIFY(!search->isRunning());
        QCOMPARE(asked("first"), 2);

        // Shown, and before it runs again a newer one is started, or that is ended.
        worker.hold(false);
        chitra::SearchController alone({opts.dataDir, opts.cacheDir, false});
        for (const bool ends : {false, true}) {
            chitra::SearchResultPtr result;
            connect(&alone, &chitra::SearchController::found, this, [&](const chitra::SearchResultPtr &found) { result = found; }, Qt::SingleShotConnection);
            alone.run("third");
            QTRY_VERIFY_WITH_TIMEOUT(result, kWorkerMs);
            alone.runAgain();
            alone.show(result);
            worker.hold(true);
            alone.run("newer");
            if (ends)
                alone.cancel();
            QCoreApplication::sendPostedEvents(&alone);
            QCOMPARE(alone.isRunning(), !ends);
            if (!ends)
                QTRY_COMPARE_WITH_TIMEOUT(asked("newer"), 1, kWorkerMs);
            alone.cancel();
            worker.hold(false);
            QCOMPARE(asked("third"), ends ? 2 : 1);
        }
    }

    // A stop asked for while a worker starts is sent once its program runs (#508). Before that the
    // child is a copy of this process, and takes the signal as this process would.
    void indexWorkerIsStoppedOnlyOnceItRuns() {
        int held[2], release[2];
        QVERIFY(::pipe2(held, O_CLOEXEC) == 0 && ::pipe2(release, O_CLOEXEC) == 0);
        QProcess worker;
        worker.setProgram("sleep");
        worker.setArguments({"600"});
        // Held before its program runs: a SIGTERM sent meanwhile waits, and is seen on release.
        worker.setChildProcessModifier([held, release] {
            sigset_t term, waiting;
            sigemptyset(&term);
            sigaddset(&term, SIGTERM);
            sigprocmask(SIG_BLOCK, &term, nullptr);
            char byte = 0;
            if (::write(held[1], &byte, 1) != 1 || ::read(release[0], &byte, 1) != 1)
                _exit(41);
            sigpending(&waiting);
            if (sigismember(&waiting, SIGTERM))
                _exit(42);
            sigprocmask(SIG_UNBLOCK, &term, nullptr);
        });
        worker.start();
        char byte = 0;
        QVERIFY(::read(held[0], &byte, 1) == 1);
        QCOMPARE(worker.state(), QProcess::Starting);
        chitra::indexworker::stop(worker);
        QVERIFY(::write(release[1], &byte, 1) == 1);
        QVERIFY(worker.waitForFinished(kWorkerMs));
        for (const int fd : {held[0], held[1], release[0], release[1]})
            ::close(fd);
        // Ended by the signal, as `sleep`; 42 would be the copy of this process, signalled too early.
        QVERIFY2(worker.exitStatus() == QProcess::CrashExit, qPrintable(QString::number(worker.exitCode())));
    }

    void indexJobStopsTheWorker_data() {
        QTest::addColumn<QString>("how");
        for (const char *how : {"stop", "quit", "quit, but it hangs", "library removed"})
            QTest::newRow(how) << how;
    }

    void indexJobStopsTheWorker() {
        QFETCH(QString, how);
        QTemporaryDir home;
        auto opts = backendOptions(home);
        opts.dataDir = home.filePath("data/chitra");
        opts.cacheDir = home.filePath("cache/chitra");
        opts.program = {QCoreApplication::applicationDirPath() + "/chitra"};
        const QMap<QByteArray, QByteArray> old{{"XDG_DATA_HOME", qgetenv("XDG_DATA_HOME")}, {"XDG_CACHE_HOME", qgetenv("XDG_CACHE_HOME")}};
        const auto restore = qScopeGuard([&] {
            for (auto it = old.cbegin(); it != old.cend(); ++it)
                it->isNull() ? qunsetenv(it.key()) : qputenv(it.key(), *it);
        });
        qputenv("XDG_DATA_HOME", home.filePath("data").toUtf8());
        qputenv("XDG_CACHE_HOME", home.filePath("cache").toUtf8());
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 3, 2)));
        SearchWorker worker(opts.dataDir);
        worker.removeIndex();
        worker.status({{"index", "missing"}, {"provider", "cpu"}});
        worker.build({QJsonObject{{"event", "start"}, {"stage", "images"}, {"total", 6}, {"provider", "CPUExecutionProvider"}}}, 0);
        worker.holdBuild(true);
        auto backend = std::make_unique<chitra::Backend>(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend->totalCount(), 6, kWorkerMs);
        QVERIFY(!backend->isIndexRunning());
        QCOMPARE(worker.asked(), QStringList()); // nothing by itself
        chitra::IndexJob *job = backend->indexJob();
        job->check("");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(job->start());
        QTRY_COMPARE_WITH_TIMEOUT(job->statusText(), QString("Getting search ready: 0 of 6"), kWorkerMs);
        QVERIFY(backend->isIndexRunning());
        QVERIFY2(worker.asked().last().startsWith("build --json-progress"), qPrintable(worker.asked().last()));
        if (how == "stop") {
            job->stop();
            QCOMPARE(job->statusText(), QString("Stopping…"));
            QTRY_VERIFY_WITH_TIMEOUT(!backend->isIndexRunning(), kWorkerMs);
            QCOMPARE(backend->noticeMessage(), QString("Stopped. What is done is kept."));
        } else if (how.startsWith("quit")) {
            const bool hangs = how != "quit";
            worker.holdStop(hangs);
            QFile pid(QDir(opts.dataDir).filePath("build-pid"));
            QVERIFY(pid.open(QIODevice::ReadOnly));
            QFile stat("/proc/" + QString::fromLatin1(pid.readAll()) + "/stat");
            QVERIFY(stat.exists());
            backend.reset();
            // Gone with the app, or on its way: a dead process waits for its parent to notice.
            QVERIFY(!stat.open(QIODevice::ReadOnly) || stat.readAll().split(')').last().trimmed().startsWith('Z'));
            QCOMPARE(worker.stopped(), hangs ? 0 : 1);
            return;
        } else {
            backend->signOut(true);
            QTRY_VERIFY_WITH_TIMEOUT(!backend->isIndexRunning(), kWorkerMs);
        }
        QTRY_COMPARE_WITH_TIMEOUT(worker.stopped(), 1, kWorkerMs);
    }

    void backendHistoryReturnsToPhotosPlacesAndGridPositions() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        // More photos than the first part of a load: Back has to wait for later chunks.
        const QVector<SyncRow> rows = syncRows("nav", QDate(2025, 3, 15), 500, 5);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath,
            "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'al1', 'album', 'Lisbon 2025');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'al1', '" + rows[0].id.toUtf8()
            + "'), ('icloud', 'al1', '" + rows[1].id.toUtf8() + "');"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        std::unique_ptr<chitra::MapTileProvider> tiles(backend.createMapTileProvider());
        auto detach = qScopeGuard([&backend] { backend.detachMapTileProvider(); });
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE(model->loadedCount(), 2500);
        QVERIFY(!backend.canGoBack() && !backend.canGoForward());
        const auto key = [&](int i) { return "icloud|" + rows[i].id; };
        const auto viewerKey = [&] { return backend.viewerAsset().value("compositeKey").toString(); };

        // A photo deep in the library, then its place on the map.
        backend.openViewer(2398);
        backend.stepViewer(1);
        QCOMPARE(viewerKey(), key(2399));
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("all"));
        QVERIFY(!backend.backOffered()); // opening a photo isn't a jump out of its context
        backend.showOnMap(38.7139, -9.1334);
        QCOMPARE(backend.activeView(), QString("map"));
        QVERIFY(!backend.viewerOpen());
        QVERIFY(backend.backOffered());
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("photo"));
        QVERIFY(backend.backTarget().value("thumbUrl").toString().startsWith("image://chitra/thumb/"));

        // Back: the photo shows at once, then rejoins its grid (←/→) once that has loaded.
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("all"));
        QVERIFY(backend.viewerOpen());
        QCOMPARE(viewerKey(), key(2399));
        QTRY_COMPARE(backend.viewerTotalCount(), 2500);
        QCOMPARE(backend.viewerIndex(), 2399);
        QCOMPARE(backend.focusedIndex(), 2399);
        QVERIFY(!backend.backOffered());
        QVERIFY(backend.canGoForward());
        backend.stepViewer(1);
        QCOMPARE(viewerKey(), key(2400));

        // Forward: the same place on the map, still offering the way back.
        backend.goForward();
        QCOMPARE(backend.activeView(), QString("map"));
        QVERIFY(!backend.viewerOpen());
        QVERIFY(backend.backOffered());
        QCOMPARE(qRound(backend.mapController()->centerLat() * 1000), 38714);
        QCOMPARE(qRound(backend.mapController()->centerLon() * 1000), -9133);

        // Back to the photo you were on, and back again to the grid on that photo.
        backend.goBack();
        QTRY_COMPARE(backend.viewerTotalCount(), 2500);
        QCOMPARE(viewerKey(), key(2400));
        backend.goBack();
        QVERIFY(!backend.viewerOpen());
        QCOMPARE(model->compositeKeyAt(backend.focusedIndex()), key(2400));
        QVERIFY(!backend.canGoBack());
        QVERIFY(backend.canGoForward());

        // The grid's position comes back by photo after a round trip through an album: the same row,
        // not its day's heading above it, and as far scrolled past the top.
        const int topRow = model->rowForAssetIndex(1500);
        QVERIFY(!model->rowAt(topRow).isHeader && model->rowAt(topRow - 1).isHeader);
        backend.noteViewportTop(topRow, 2024, 6, 12.5);
        backend.openAlbum("icloud", "al1");
        QVERIFY(!backend.canGoForward()); // a new step drops the forward ones
        QTRY_COMPARE(backend.totalCount(), 2);
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("all"));
        QSignalSpy positions(&backend, &chitra::Backend::navigationPositionRequested);
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("all"));
        QTRY_COMPARE(model->loadedCount(), 2500);
        QTRY_COMPARE(model->compositeKeyAt(backend.focusedIndex()), key(2400));
        QCOMPARE(positions.count(), 1);
        QCOMPARE(positions.at(0).at(0).toInt(), topRow);
        QCOMPARE(positions.at(0).at(4).toReal(), 12.5);
        backend.goForward();
        QCOMPARE(backend.activeAlbumId(), QString("al1"));
        QTRY_COMPARE(backend.totalCount(), 2);
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("all"));

        // From Places, a photo comes back with the list it was opened from.
        backend.openMap();
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("album"));
        QCOMPARE(backend.backTarget().value("title").toString(), QString("Lisbon 2025"));
        backend.openViewerForKeys({key(5), key(6), key(7)}, 1);
        QCOMPARE(backend.viewerTotalCount(), 3);
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("places"));
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("map"));
        QVERIFY(!backend.viewerOpen());
        backend.goForward();
        QVERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerTotalCount(), 3);
        QCOMPARE(backend.viewerIndex(), 1);
        QCOMPARE(viewerKey(), key(6));
    }

    // #183: the portal is told which window to open its dialog over. On X11 that is the
    // window's id in hex; Wayland would need an xdg-foreign handle (see portalParentWindow).
    void portalParentWindowNamesTheX11Window() {
        QCOMPARE(chitra::portalParentWindow("xcb", 0x3a00007), QString("x11:3a00007"));
        QCOMPARE(chitra::portalParentWindow("xcb", 0), QString());
        QCOMPARE(chitra::portalParentWindow("wayland", 42), QString());
        QCOMPARE(chitra::portalParentWindow("offscreen", 42), QString());
    }

    // #183: against a stand-in portal. With no portal, or a portal without a file chooser
    // backend, the picker says what to install; it then cancels and picks normally once one
    // is there, without restarting the app.
    void portalPickerExplainsAMissingPortalAndRecovers() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QTemporaryDir dir;
        chitra::PortalFilePicker picker(QDBusConnection::sessionBus(), service);
        QSignalSpy failed(&picker, &chitra::FilePicker::failed);
        QSignalSpy cancelled(&picker, &chitra::FilePicker::cancelled);
        QSignalSpy saved(&picker, &chitra::FilePicker::savePathPicked);
        const auto explainsTheFix = [](const QString &message) {
            return message.contains("xdg-desktop-portal ") && message.contains("xdg-desktop-portal-gtk")
                && !message.contains("org.freedesktop");
        };

        picker.pickDirectory("Choose Export Folder");
        QTRY_COMPARE(failed.size(), 1);
        QVERIFY2(explainsTheFix(failed.at(0).at(0).toString()), qPrintable(failed.at(0).at(0).toString()));

        FakePortal portal(service);
        portal.fileChooser = false;
        QVERIFY(portal.start());
        picker.saveFile("Export Original", "a.jpg");
        QTRY_COMPARE(failed.size(), 2);
        QVERIFY2(explainsTheFix(failed.at(1).at(0).toString()), qPrintable(failed.at(1).at(0).toString()));

        // A backend is installed; the user tries again.
        portal.fileChooser = true;
        portal.response = 1;
        picker.saveFile("Export Original", "a.jpg");
        QTRY_COMPARE(cancelled.size(), 1);
        portal.response = 0;
        portal.uris = {QUrl::fromLocalFile(dir.filePath("a.jpg")).toString()};
        picker.saveFile("Export Original", "a.jpg");
        QTRY_COMPARE(saved.size(), 1);
        QCOMPARE(saved.at(0).at(0).toString(), dir.filePath("a.jpg"));
        QCOMPARE(failed.size(), 2);
        QCOMPARE(cancelled.size(), 1);

        QCOMPARE(portal.calls.size(), 2);
        const QDBusMessage &call = portal.calls.last();
        QCOMPARE(call.member(), QString("SaveFile"));
        QCOMPARE(call.arguments().value(1).toString(), QString("Export Original"));
        QCOMPARE(portal.options(1).value("current_name").toString(), QString("a.jpg"));
        QCOMPARE(portal.options(1).value("modal").toBool(), true);
    }

    // F1.18: a slideshow holds idle off through the portal while it runs, and lets go on every
    // way out: stopped, the viewer closed under it, stopped before the portal answered, the
    // app quitting. A portal that crashes leaves nothing to release; without one the
    // slideshow runs anyway. It steps the viewer, shows a video's still without its clip, and
    // ends on the last photo shown.
    void slideshowHoldsOffIdleAndReleasesItOnEveryExit() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString photo = dir.filePath("photo.png");
        const QString clip = dir.filePath("clip.mp4");
        QVERIFY(writeTestImage(photo, Qt::red));
        QVERIFY(write(clip, "fake-mp4"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo icloud{"icloud", "icloud", "iCloud Photos", "{}", 0, 0};
            QVERIFY(db.upsertSource(icloud));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 4; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = i == 3 ? QString("vid") : QString("p%1").arg(i);
                a.filename = a.assetId + (i == 3 ? ".mp4" : ".png");
                a.captureEpochMs = 1760000010000LL - i * 1000;
                a.localDay = 20251009;
                a.flags = i == 3 ? chitra::FlagVideo : chitra::FlagNone;
                files.insert(a.assetId, i == 3 ? clip : photo);
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, files));
        }
        chitra::Backend::Options opts = backendOptions(dir);
        opts.portalService = service;
        FakePortal portal(service);
        QVERIFY(portal.start());
        {
            chitra::Backend backend(opts);
            QTRY_COMPARE(backend.totalCount(), 4);

            // From the grid: at the focused photo, without a step in history.
            backend.setFocusedIndex(1);
            const bool couldGoBack = backend.canGoBack();
            backend.startSlideshow();
            QVERIFY(backend.slideshowRunning());
            QVERIFY(backend.viewerOpen());
            QCOMPARE(backend.viewerAsset().value("compositeKey").toString(), QString("icloud|p1"));
            QCOMPARE(backend.canGoBack(), couldGoBack);
            QTRY_VERIFY(backend.idleInhibited());
            QCOMPARE(portal.inhibits().size(), 1);
            const QDBusMessage inhibit = portal.inhibits().at(0);
            QCOMPARE(inhibit.member(), QString("Inhibit"));
            QCOMPARE(inhibit.arguments().value(1).toUInt(), 8u); // idle
            QVERIFY(!qdbus_cast<QVariantMap>(inhibit.arguments().value(2)).value("reason").toString().isEmpty());
            QCOMPARE(backend.viewerAssetAt(3).value("compositeKey").toString(), QString("icloud|vid"));
            QVERIFY(backend.viewerAssetAt(4).isEmpty());

            // The slideshow steps the viewer; a video shows its still, with no clip to play.
            backend.stepViewer(2);
            QCOMPARE(backend.viewerAsset().value("compositeKey").toString(), QString("icloud|vid"));
            QVERIFY(backend.viewerMediaUrl().isEmpty());
            backend.stopSlideshow();
            QVERIFY(!backend.slideshowRunning());
            QVERIFY(!backend.viewerOpen());
            QCOMPARE(backend.focusedIndex(), 3);
            QCOMPARE(backend.canGoBack(), couldGoBack);
            QTRY_COMPARE(portal.closed().size(), 1);
            QCOMPARE(portal.closed().at(0), FakePortal::requestPath(inhibit));
            QVERIFY(!backend.idleInhibited());

            // From the viewer: it stays open after, and the video's clip comes back.
            backend.openViewer(3);
            QVERIFY(!backend.viewerMediaUrl().isEmpty());
            backend.startSlideshow();
            QVERIFY(backend.viewerMediaUrl().isEmpty());
            QTRY_VERIFY(backend.idleInhibited());
            backend.stopSlideshow();
            QVERIFY(backend.viewerOpen());
            QVERIFY(!backend.viewerMediaUrl().isEmpty());
            QTRY_COMPARE(portal.closed().size(), 2);

            // Whatever closes the viewer ends the slideshow in it.
            backend.startSlideshow();
            QTRY_VERIFY(backend.idleInhibited());
            backend.closeViewer();
            QVERIFY(!backend.slideshowRunning());
            QTRY_COMPARE(portal.closed().size(), 3);

            // Stopped before the portal answered: what it grants is released when it arrives.
            portal.holdInhibit = true;
            backend.startSlideshow();
            QTRY_COMPARE(portal.heldInhibits(), 1);
            backend.stopSlideshow();
            portal.answerHeldInhibits();
            QTRY_COMPARE(portal.closed().size(), 4);
            QCOMPARE(portal.closed().last(), FakePortal::requestPath(portal.inhibits().last()));
            QVERIFY(!backend.idleInhibited());
            portal.holdInhibit = false;

            // The portal crashes mid-slideshow: its inhibition went with it, nothing hangs.
            backend.startSlideshow();
            QTRY_VERIFY(backend.idleInhibited());
            portal.stop();
            QTRY_VERIFY(!backend.idleInhibited());
            QVERIFY(backend.slideshowRunning());
            backend.stopSlideshow();

            // No portal: the slideshow runs all the same.
            backend.startSlideshow();
            QVERIFY(backend.slideshowRunning());
            QVERIFY(backend.viewerOpen());
            backend.stopSlideshow();
            QVERIFY(!backend.viewerOpen());
            // The portal registers on a connection of its own. The bus answers the app's in
            // order, so after this round trip it has refused the request above: the portal
            // that starts next can't be the one to get it (#383).
            QVERIFY(!QDBusConnection::sessionBus().interface()->isServiceRegistered(service));

            // Quitting mid-slideshow lets go too.
            QVERIFY(portal.start());
            backend.startSlideshow();
            QTRY_VERIFY(backend.idleInhibited());
            QCOMPARE(portal.closed().size(), 4);
        }
        QTRY_COMPARE(portal.closed().size(), 5);
        QCOMPARE(portal.closed().last(), FakePortal::requestPath(portal.inhibits().last()));
        QCOMPARE(portal.inhibits().size(), 6);
    }

    // F1.18: every rule of the slideshow (what is shown, what is next, whether it is ready) is
    // one function of its state and an event (slideshow.mjs), driven here directly by the
    // scenarios in slideshow_scenarios.mjs.
    void slideshowDecidesEachEventFromItsState() {
        QJSEngine engine;
        const QJSValue logic = engine.importModule(QStringLiteral(":/slideshow.mjs"));
        QVERIFY2(!logic.isError(), qPrintable(logic.toString()));
        const QJSValue scenarios = engine.importModule(QFINDTESTDATA("../tests/slideshow_scenarios.mjs"));
        QVERIFY2(!scenarios.isError(), qPrintable(scenarios.toString()));
        const QJSValue run = scenarios.property("run");
        QVERIFY(run.isCallable());
        const QJSValue problems = run.call({logic});
        QVERIFY2(!problems.isError(), qPrintable(problems.toString()));
        QStringList failures;
        for (int i = 0; i < problems.property("length").toInt(); ++i)
            failures << problems.property(i).toString();
        QVERIFY2(failures.isEmpty(), qPrintable(failures.join('\n')));
    }

    // #325 review: two images of the same photo share its download (the viewer's and a
    // slideshow's, a grid tile's and a copy's). One no longer shown cancels it only when
    // nothing else waits for it.
    void aCancelledImageLeavesASharedDownloadRunning() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "far";
            a.filename = "far.jpg";
            a.captureEpochMs = 1760000010000LL;
            a.localDay = 20251009;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a}));
        }
        const QString log = dir.filePath("commands.log");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd in ('fetch_assets', 'cancel_fetches'):\n"
            "        with open('") + log.toUtf8() + QByteArray("', 'a') as f:\n"
            "            f.write(cmd + ' ' + msg.get('tier', '') + '\\n')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        const auto logged = [&] {
            QFile f(log);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts)
                                               : QStringList();
        };

        std::unique_ptr<QQuickImageResponse> viewer(provider->requestImageResponse("display/icloud%7Cfar?r=0", QSize(64, 64)));
        std::unique_ptr<QQuickImageResponse> slideshow(provider->requestImageResponse("display/icloud%7Cfar?r=0", QSize(64, 64)));
        QTRY_VERIFY(logged().contains("fetch_assets display"));
        slideshow->cancel();
        QCoreApplication::processEvents(); // the cancellation reaches the backend
        QTest::qWait(50);
        QVERIFY2(!logged().contains("cancel_fetches display"), qPrintable(logged().join(", ")));
        viewer->cancel(); // the last one: the download stops
        QTRY_VERIFY2(logged().contains("cancel_fetches display"), qPrintable(logged().join(", ")));
        QCOMPARE(logged().count("cancel_fetches display"), 1);

        // A response deleted without being cancelled waits for nothing: cancelling the one
        // left still stops the download.
        std::unique_ptr<QQuickImageResponse> gone(provider->requestImageResponse("display/icloud%7Cfar?r=0", QSize(64, 64)));
        std::unique_ptr<QQuickImageResponse> kept(provider->requestImageResponse("display/icloud%7Cfar?r=0", QSize(64, 64)));
        QTRY_COMPARE(logged().count("fetch_assets display"), 2);
        gone.reset();
        kept->cancel();
        QTRY_VERIFY2(logged().count("cancel_fetches display") == 2, qPrintable(logged().join(", ")));
    }

    // F1.18 (#325 review): on Places, Shift+S does nothing on the map itself; from a photo
    // opened there it plays that place's list, in its order, wrapping round.
    void slideshowPlaysAPlacesListButNotTheMap() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString photo = dir.filePath("photo.png");
        QVERIFY(writeTestImage(photo, Qt::red));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (int i = 0; i < 3; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("p%1").arg(i);
                a.filename = a.assetId + ".png";
                a.captureEpochMs = 1760000010000LL - i * 1000;
                a.localDay = 20251009;
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, {{"p0", photo}, {"p1", photo}, {"p2", photo}}));
        }
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 3);
        const auto keyAt = [&](int i) { return backend.viewerAssetAt(i).value("compositeKey").toString(); };
        const auto viewerKey = [&] { return backend.viewerAsset().value("compositeKey").toString(); };

        backend.openMap();
        QCOMPARE(backend.activeView(), QString("map"));
        backend.startSlideshow();
        QVERIFY(!backend.slideshowRunning());
        QVERIFY(!backend.viewerOpen());

        backend.openViewerForKeys({"icloud|p2", "icloud|p0", "icloud|p1"}, 0);
        QCOMPARE(backend.viewerTotalCount(), 3);
        QCOMPARE(QStringList({keyAt(0), keyAt(1), keyAt(2)}), QStringList({"icloud|p2", "icloud|p0", "icloud|p1"}));
        QVERIFY(backend.viewerAssetAt(3).isEmpty());
        QVERIFY(backend.viewerAssetAt(-1).isEmpty());
        backend.startSlideshow();
        QVERIFY(backend.slideshowRunning());
        // The steps the slideshow takes: on through the list, then back round to its start.
        backend.stepViewer(1);
        QCOMPARE(viewerKey(), QString("icloud|p0"));
        backend.stepViewer(1);
        QCOMPARE(viewerKey(), QString("icloud|p1"));
        backend.stepViewer(-2);
        QCOMPARE(viewerKey(), QString("icloud|p2"));
        backend.stopSlideshow();
        QVERIFY(!backend.slideshowRunning());
        QVERIFY(backend.viewerOpen()); // it was open before: it stays, on the last photo
        QCOMPARE(viewerKey(), QString("icloud|p2"));
        QCOMPARE(backend.viewerTotalCount(), 3);
    }

    // #325 review: a slideshow ends with the viewer it runs in, also when a sync empties the
    // view and the viewer closes on its own; and a clip that finishes downloading after the
    // slideshow started (asked for by the viewer before it) isn't played behind it.
    void slideshowEndsWithItsViewAndIgnoresALateClip() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString photo = dir.filePath("photo.png");
        QVERIFY(writeTestImage(photo, Qt::red));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset vid;
            vid.sourceId = "icloud";
            vid.assetId = "vid";
            vid.filename = "vid.mov";
            vid.captureEpochMs = 1760000010000LL;
            vid.localDay = 20251009;
            vid.flags = chitra::FlagVideo;
            chitra::LightAsset still = vid;
            still.assetId = "p0";
            still.filename = "p0.png";
            still.captureEpochMs -= 1000;
            still.flags = chitra::FlagNone;
            QVERIFY(fixtures::seedAssets(db, "icloud", {vid, still}, {{"p0", photo}}));
        }
        // Acts on lines appended to a control file: "clip" lands vid's video, "batch" says
        // the catalog changed, "mark N" reports N synced (a marker that the lines before it
        // were handled).
        const QString control = dir.filePath("control");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(control, ""));
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys, threading, time\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "control = Path(__file__).with_name('control')\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "def act(cmd, arg=''):\n"
            "    if cmd == 'clip':\n"
            "        rel = 'video/00/00/vid.mov'\n"
            "        (cache_dir / rel).parent.mkdir(parents=True, exist_ok=True)\n"
            "        (cache_dir / rel).write_bytes(b'late-clip')\n"
            "        emit({'event': 'asset_ready', 'asset_id': 'vid', 'tier': 'video', 'cache_key': 'icloud|vid', 'rel_path': rel})\n"
            "    elif cmd == 'batch':\n"
            "        emit({'event': 'catalog_batch', 'inserted': 0, 'updated': 0, 'deleted': 2})\n"
            "    elif cmd == 'mark':\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': int(arg), 'total': int(arg)})\n"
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
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto sidecar = [&](const QByteArray &line) {
            QFile f(control);
            return f.open(QIODevice::WriteOnly | QIODevice::Append) && f.write(line + '\n') == line.size() + 1;
        };
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_COMPARE(backend.totalCount(), 2);

        // The viewer asks for the video's clip; a slideshow starts before it lands.
        backend.openViewer(0);
        QCOMPARE(backend.viewerAsset().value("compositeKey").toString(), QString("icloud|vid"));
        QVERIFY(backend.viewerMediaLoading());
        backend.startSlideshow();
        QVERIFY(backend.slideshowRunning());
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(sidecar("clip") && sidecar("mark 7"));
        QTRY_COMPARE(backend.syncSynced(), 7);
        QVERIFY(backend.viewerMediaUrl().isEmpty());
        QVERIFY(backend.slideshowRunning());
        backend.stopSlideshow();
        QVERIFY(backend.viewerOpen());
        backend.closeViewer();

        // From the grid; then a sync removes every photo in the view.
        backend.startSlideshow();
        QVERIFY(backend.slideshowRunning() && backend.viewerOpen());
        QVERIFY(execSql(dir.filePath("data/catalog.db"), "UPDATE assets SET is_deleted = 1;"));
        QVERIFY(sidecar("batch"));
        QTRY_COMPARE(backend.totalCount(), 0);
        QTRY_VERIFY(!backend.viewerOpen());
        QVERIFY(!backend.slideshowRunning());
    }

    // #183, export's side: no portal leaves the selection unexported with the fix named, and
    // exporting again once a portal is there writes the files.
    void exportWithoutAPortalSaysWhatToInstallAndWorksOnRetry() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos") && QDir(dir.path()).mkpath("exports"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")) && db.open());
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (const char *id : {"red", "blue"}) {
                chitra::LightAsset a = lightAsset(id, 20261209, 1765000000000LL);
                a.filename = QStringLiteral("%1.png").arg(id);
                files.insert(a.assetId, dir.filePath("photos/" + a.filename));
                QVERIFY(writeTestImage(files.value(a.assetId), id == QLatin1String("red") ? Qt::red : Qt::blue));
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), assets, files));
        }
        FakePortal portal(service);
        chitra::PortalFilePicker picker(QDBusConnection::sessionBus(), service);
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 2);
        backend.toggleSelected(0);
        backend.toggleSelected(1);

        backend.exportCurrentOrSelected();
        QTRY_VERIFY2(backend.errorMessage().contains("xdg-desktop-portal"), qPrintable(backend.errorMessage()));
        QVERIFY(QDir(dir.filePath("exports")).isEmpty());

        QVERIFY(portal.start());
        portal.uris = {QUrl::fromLocalFile(dir.filePath("exports")).toString()};
        backend.exportCurrentOrSelected();
        QTRY_COMPARE(QDir(dir.filePath("exports")).entryList(QDir::Files),
                     QStringList({"blue.png", "red.png"}));
        QCOMPARE(portal.calls.size(), 1);
        QCOMPARE(portal.calls.first().member(), QString("OpenFile"));
        QCOMPARE(portal.options(0).value("directory").toBool(), true);
    }

    void backendBatchExportHandlesDuplicateFilenames() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos/sub1"));
        QVERIFY(QDir(dir.path()).mkpath("photos/sub2"));
        QVERIFY(QDir(dir.path()).mkpath("exports"));
        QVERIFY(writeTestImage(dir.filePath("photos/sub1/IMG_0001.png"), Qt::red, 32, 24));
        QVERIFY(writeTestImage(dir.filePath("photos/sub2/IMG_0001.png"), Qt::blue, 32, 24));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")) && db.open());
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (const char *sub : {"sub1", "sub2"}) {
                chitra::LightAsset a = lightAsset(sub, 20261209, 1765000000000LL);
                a.filename = QStringLiteral("IMG%1%3.png"); // no place markers
                files.insert(a.assetId, dir.filePath(QStringLiteral("photos/%1/IMG_0001.png").arg(sub)));
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), assets, files));
        }

        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 2);

        backend.toggleSelected(0);
        backend.toggleSelected(1);
        picker.nextDirectory = dir.filePath("exports");
        backend.exportCurrentOrSelected();

        QTRY_VERIFY(QFileInfo::exists(dir.filePath("exports/IMG%1%3.png"))
                    && QFileInfo::exists(dir.filePath("exports/IMG%1%3_1.png")));
        QTRY_COMPARE(QDir(dir.filePath("exports")).entryList(QDir::Files).size(), 2);
        const QStringList exported = QDir(dir.filePath("exports")).entryList(QDir::Files);
        QVERIFY(exported.contains("IMG%1%3.png"));
        QVERIFY(exported.contains("IMG%1%3_1.png"));
    }

    void backendSanitizesPathTraversalExportFilenames() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        QVERIFY(QDir(dir.path()).mkpath("cache"));
        const QString destDir = dir.filePath("exports/nested/dest");
        QVERIFY(QDir().mkpath(destDir));

        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo src;
            src.sourceId = QStringLiteral("icloud");
            src.kind = QStringLiteral("icloud");
            src.label = QStringLiteral("iCloud Photos");
            QVERIFY(db.upsertSource(src));

            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("chk_evil", chitra::CacheTier::Original, "jpg", QByteArray("evil-bytes")).isEmpty());
            QVERIFY(!cache.storeBytes("chk_dotdot", chitra::CacheTier::Original, "jpg", QByteArray("dotdot-bytes")).isEmpty());

            chitra::LightAsset a1;
            a1.sourceId = QStringLiteral("icloud");
            a1.assetId = QStringLiteral("asset-evil");
            a1.filename = QStringLiteral("../../evil.jpg");
            a1.originalChecksum = QStringLiteral("chk_evil");
            a1.captureEpochMs = 1700000002000LL;
            a1.localDay = 20261209;

            chitra::LightAsset a2;
            a2.sourceId = QStringLiteral("icloud");
            a2.assetId = QStringLiteral("asset-dotdot");
            a2.filename = QStringLiteral("..");
            a2.originalChecksum = QStringLiteral("chk_dotdot");
            a2.captureEpochMs = 1700000001000LL;
            a2.localDay = 20261209;

            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), {a1, a2}));
        }

        FakeFilePicker picker;
        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath("data");
        opts.cacheDir = dir.filePath("cache");
        opts.sessionDir = dir.filePath("sess");
        opts.autoStartICloud = false;

        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 2);

        backend.toggleSelected(0);
        backend.toggleSelected(1);
        picker.nextDirectory = destDir;
        backend.exportCurrentOrSelected();

        QTRY_VERIFY(QFileInfo::exists(QDir(destDir).filePath("evil.jpg"))
                    && QFileInfo::exists(QDir(destDir).filePath("asset-dotdot.jpg")));
        QTRY_COMPARE(QDir(destDir).entryList(QDir::Files).size(), 2);
        QVERIFY(!QFileInfo::exists(dir.filePath("exports/evil.jpg")));
        QVERIFY(!QFileInfo::exists(dir.filePath("exports/nested/evil.jpg")));
    }

    // #2: what each kind of photo becomes when dragged out, and what is downloaded when missing.
    void dragOutPicksFormatsAndNames() {
        using chitra::CacheTier;
        using chitra::dragout::resolveSource;
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"));
        const auto cloud = [](const char *id, const char *name, quint8 flags = chitra::FlagNone) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = id;
            a.filename = name;
            a.flags = flags;
            return a;
        };

        // HEIC: the display JPEG under the photo's own name, even when the HEIC is cached.
        chitra::LightAsset heic = cloud("heic", "IMG_0001.HEIC");
        const QString heicDisplay = cache.storeBytes(heic.compositeKey(), CacheTier::Display, "jpg", "display");
        QVERIFY(!heicDisplay.isEmpty());
        heic.originalChecksum = "orig_heic";
        QVERIFY(!cache.storeBytes("orig_heic", CacheTier::Original, "HEIC", "heic").isEmpty());
        chitra::dragout::Source s = resolveSource(heic, cache);
        QCOMPARE(s.path, heicDisplay);
        QCOMPARE(s.fileName, QString("IMG_0001.jpg"));

        s = resolveSource(cloud("heic2", "IMG_0002.HEIC"), cache);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Display);
        QCOMPARE(s.fileName, QString("IMG_0002.jpg"));

        // Unedited JPEG: the original bytes, downloaded as an original when missing.
        chitra::LightAsset jpg = cloud("jpg", "IMG_0003.JPG");
        jpg.originalChecksum = "orig_jpg";
        s = resolveSource(jpg, cache);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Original);
        QCOMPARE(s.fileName, QString("IMG_0003.JPG"));
        const QString jpgOriginal = cache.storeBytes("orig_jpg", CacheTier::Original, "JPG", "jpeg");
        QCOMPARE(resolveSource(jpg, cache).path, jpgOriginal);

        // Edited JPEG: the display rendition, which carries the edit.
        chitra::LightAsset edited = cloud("edited", "IMG_0004.JPG", chitra::FlagEdited);
        edited.originalChecksum = "orig_jpg";
        edited.editedChecksum = "edit_cs";
        const QString editedDisplay = cache.storeBytes("edit_cs", CacheTier::Display, "jpg", "edited");
        s = resolveSource(edited, cache);
        QCOMPARE(s.path, editedDisplay);
        QCOMPARE(s.fileName, QString("IMG_0004.jpg"));

        // Live Photo: the still.
        s = resolveSource(cloud("live", "IMG_0005.HEIC", chitra::FlagLivePhoto), cache);
        QCOMPARE(s.fetchTier, CacheTier::Display);
        QCOMPARE(s.fileName, QString("IMG_0005.jpg"));

        // Video: the original when cached, else the playback copy, else download the playback copy.
        chitra::LightAsset video = cloud("vid", "CLIP.MOV", chitra::FlagVideo);
        s = resolveSource(video, cache);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Video);
        QCOMPARE(s.fileName, QString("CLIP.MOV"));
        const QString playback = cache.storeBytes(video.compositeKey(), CacheTier::Video, "mp4", "playback");
        s = resolveSource(video, cache);
        QCOMPARE(s.path, playback);
        QCOMPARE(s.fileName, QString("CLIP.mp4"));
        video.originalChecksum = "orig_vid";
        const QString videoOriginal = cache.storeBytes("orig_vid", CacheTier::Original, "MOV", "original");
        s = resolveSource(video, cache);
        QCOMPARE(s.path, videoOriginal);
        QCOMPARE(s.fileName, QString("CLIP.MOV"));

        // A catalog filename never names a path outside the staging folder.
        QCOMPARE(resolveSource(cloud("evil", "../../etc/IMG.HEIC"), cache).fileName, QString("IMG.jpg"));
    }

    // #283: drag.format decides which file a photo hands over; a video is the same in every
    // format. Checked on the bytes and the real format of the staged file, for an edited
    // photo (whose original differs from what it shows), an unedited JPEG, a HEIC and a video.
    void dragOutFormatSettingHandsOverTheChosenFile() {
        using chitra::CacheTier;
        const auto jpegBytes = [](QRgb color, int size) {
            QImage img(size, size, QImage::Format_RGB32);
            img.fill(color);
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            img.save(&buffer, "JPG");
            return bytes;
        };
        const QByteArray editedDisplay = jpegBytes(0xffd02040, 40); // what the photo shows, with the edit
        const QByteArray editedOriginal = jpegBytes(0xff2040d0, 48); // what the camera made
        const QByteArray plainDisplay = jpegBytes(0xff20d040, 32);
        const QByteArray plainOriginal = jpegBytes(0xff20d040, 64);
        const QByteArray heicDisplay = jpegBytes(0xffd0d020, 36);
        const QByteArray heicOriginal = QByteArray::fromHex("0000001866747970686569630000000068656963") + "pixels";
        const QByteArray videoOriginal = QByteArray::fromHex("0000001466747970717420200000000071742020") + "frames";
        QVERIFY(editedDisplay != editedOriginal && plainDisplay != plainOriginal);

        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            const char *rows[][3] = {{"edited", "IMG_E.JPG", "orig_e"}, {"plain", "IMG_P.JPG", "orig_p"},
                                     {"heic", "IMG_H.HEIC", "orig_h"}, {"video", "CLIP.MOV", "orig_v"},
                                     {"odd", "IMG_O.HEIC", "orig_o"}};
            qint64 capture = 1760000040000LL;
            for (const auto &row : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = row[0];
                a.filename = row[1];
                a.originalChecksum = row[2];
                a.captureEpochMs = capture -= 1000;
                a.localDay = 20251009;
                if (a.assetId == "video")
                    a.flags = chitra::FlagVideo;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            QVERIFY(execSql(dir.filePath("data/catalog.db"),
                            "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_cs' WHERE asset_id = 'edited';"));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("edit_cs", CacheTier::Display, "jpg", editedDisplay).isEmpty());
            QVERIFY(!cache.storeBytes("orig_e", CacheTier::Original, "JPG", editedOriginal).isEmpty());
            QVERIFY(!cache.storeBytes("icloud|plain", CacheTier::Display, "jpg", plainDisplay).isEmpty());
            QVERIFY(!cache.storeBytes("orig_p", CacheTier::Original, "JPG", plainOriginal).isEmpty());
            QVERIFY(!cache.storeBytes("icloud|heic", CacheTier::Display, "jpg", heicDisplay).isEmpty());
            QVERIFY(!cache.storeBytes("orig_h", CacheTier::Original, "HEIC", heicOriginal).isEmpty());
            QVERIFY(!cache.storeBytes("orig_v", CacheTier::Original, "MOV", videoOriginal).isEmpty());
            // iCloud sometimes serves the HEIC itself as the display rendition.
            QVERIFY(!cache.storeBytes("icloud|odd", CacheTier::Display, "jpg", heicOriginal).isEmpty());
        }

        chitra::Backend::Options opts = backendOptions(dir);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 5);
        QList<QList<QUrl>> launched;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &) { launched.push_back(urls); });

        struct Handed {
            QString name;
            QByteArray bytes;
            QString format; // sniffed from the file itself
        };
        const auto drag = [&](int index) {
            const int before = launched.size();
            backend.beginDragOut(index);
            if (!QTest::qWaitFor([&] { return launched.size() > before; }, 5000))
                return Handed{};
            const QString path = launched.last().value(0).toLocalFile();
            // Only a staged copy counts, never the cache's own file.
            if (!path.startsWith(backend.dragStagingRoot() + "/"))
                return Handed{};
            return Handed{QFileInfo(path).fileName(), readFile(path), chitra::dragout::sniffImageSuffix(path)};
        };
        const auto check = [&](const QString &what, int index, const QString &name, const QByteArray &bytes,
                               const QString &format) {
            const Handed h = drag(index);
            QVERIFY2(!h.name.isEmpty(), qPrintable(what + ": no staged drag"));
            QCOMPARE(h.name, name);
            QVERIFY2(h.bytes == bytes, qPrintable(what + ": handed over other bytes"));
            QCOMPARE(h.format, format);
        };
        const auto formatInForce = [&] {
            for (const QVariant &entry : backend.settings())
                if (entry.toMap().value("id") == "drag.format")
                    return entry.toMap().value("value");
            return QVariant();
        };
        const auto setFormat = [&](const char *value) {
            backend.setSetting("drag.format", value);
            QTRY_COMPARE(formatInForce(), QVariant(value));
        };
        const auto expectAll = [&](const char *format, const QByteArray &edited, const QString &editedName,
                                   const QByteArray &plain, const QString &plainName, const QByteArray &heic,
                                   const QString &heicName, const QString &heicFormat) {
            const QString f = QString::fromLatin1(format);
            check(f + " edited", 0, editedName, edited, "jpg");
            check(f + " unedited", 1, plainName, plain, "jpg");
            check(f + " heic", 2, heicName, heic, heicFormat);
            // A video never changes; its extension is not the oracle, its bytes are.
            const Handed v = drag(3);
            QCOMPARE(v.name, QString("CLIP.MOV"));
            QVERIFY2(v.bytes == videoOriginal, qPrintable(f + " video"));
            // The display rendition is handed over as it is, never relabeled as a JPEG: here
            // iCloud supplied a HEIC, so the file keeps what it is.
            if (QString(format) != "original")
                check(f + " heic rendition", 4, "IMG_O.heic", heicOriginal, "heic");
        };

        // Default: today's behavior.
        QCOMPARE(formatInForce(), QVariant("auto"));
        expectAll("auto", editedDisplay, "IMG_E.jpg", plainOriginal, "IMG_P.JPG", heicDisplay, "IMG_H.jpg", "jpg");

        setFormat("jpeg"); // every photo as iCloud's display JPEG
        expectAll("jpeg", editedDisplay, "IMG_E.jpg", plainDisplay, "IMG_P.jpg", heicDisplay, "IMG_H.jpg", "jpg");

        setFormat("original"); // the camera's files: the edit is not in them
        expectAll("original", editedOriginal, "IMG_E.JPG", plainOriginal, "IMG_P.JPG", heicOriginal, "IMG_H.HEIC", "heic");

        // A value the setting doesn't have is refused and changes nothing.
        backend.setSetting("drag.format", "png");
        QCOMPARE(formatInForce(), QVariant("original"));
        backend.setSetting("drag.format", QVariant()); // reset: back to today's behavior
        QTRY_COMPARE(formatInForce(), QVariant("auto"));
        check("reset", 0, "IMG_E.jpg", editedDisplay, "jpg");
    }

    // #283: an original that isn't cached is fetched as an original, never as the display JPEG.
    void dragOutFormatPicksWhatToDownload() {
        using chitra::CacheTier;
        using chitra::dragout::Format;
        using chitra::dragout::resolveSource;
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"));
        chitra::LightAsset heic;
        heic.sourceId = "icloud";
        heic.assetId = "heic";
        heic.filename = "IMG_1.HEIC";
        heic.originalChecksum = "orig";

        auto s = resolveSource(heic, cache, Format::Original);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Original);
        QCOMPARE(s.fileName, QString("IMG_1.HEIC"));
        s = resolveSource(heic, cache, Format::Jpeg);
        QCOMPARE(s.fetchTier, CacheTier::Display);
        QCOMPARE(s.fileName, QString("IMG_1.jpg"));
        QCOMPARE(resolveSource(heic, cache).fetchTier, CacheTier::Display); // Auto

        chitra::LightAsset video = heic;
        video.assetId = "vid";
        video.filename = "CLIP.MOV";
        video.flags = chitra::FlagVideo;
        for (const Format format : {Format::Auto, Format::Jpeg, Format::Original}) {
            s = resolveSource(video, cache, format);
            QCOMPARE(s.fetchTier, CacheTier::Video);
            QCOMPARE(s.fileName, QString("CLIP.MOV"));
        }
        QCOMPARE(chitra::dragout::formatFromSetting("jpeg"), Format::Jpeg);
        QCOMPARE(chitra::dragout::formatFromSetting("original"), Format::Original);
        QCOMPARE(chitra::dragout::formatFromSetting("auto"), Format::Auto);
        QCOMPARE(chitra::dragout::formatFromSetting(""), Format::Auto);
    }

    void dragOutStagingNamesFilesAndPreview() {
        using namespace chitra::dragout;
        QTemporaryDir dir;

        QSet<QString> claimed;
        QCOMPARE(uniqueName("IMG_1.jpg", claimed), QString("IMG_1.jpg"));
        QCOMPARE(uniqueName("IMG_1.jpg", claimed), QString("IMG_1_1.jpg"));
        QCOMPARE(uniqueName("IMG_1.jpg", claimed), QString("IMG_1_2.jpg"));
        QCOMPARE(uniqueName("IMG%1%3.jpg", claimed), QString("IMG%1%3.jpg"));
        QCOMPARE(uniqueName("IMG%1%3.jpg", claimed), QString("IMG%1%3_1.jpg"));

        // iCloud sometimes serves the HEIC itself as the display rendition.
        const QString servedHeic = dir.filePath("served.jpg");
        QVERIFY(write(servedHeic, QByteArray("\0\0\0\x18" "ftypheic", 12) + QByteArray(32, 'x')));
        QCOMPARE(nameMatchingContent("IMG_7.jpg", servedHeic), QString("IMG_7.heic"));
        const QString realJpeg = dir.filePath("real.jpg");
        QVERIFY(writeTestImage(realJpeg, Qt::red, 64, 48));
        QCOMPARE(nameMatchingContent("IMG_8.JPEG", realJpeg), QString("IMG_8.JPEG"));
        const QString unknown = dir.filePath("unknown.bin");
        QVERIFY(write(unknown, "not an image"));
        QCOMPARE(nameMatchingContent("IMG_9.jpg", unknown), QString("IMG_9.jpg"));

        // Staged files have the cached bytes; removing one leaves the cache alone.
        QVERIFY(QDir().mkpath(dir.filePath("stage")));
        const QString cached = dir.filePath("cached.bin");
        QVERIFY(write(cached, "cached-bytes"));
        const QString staged = dir.filePath("stage/IMG_1.jpg");
        QString err;
        QVERIFY2(placeFile(cached, staged, &err), qPrintable(err));
        QCOMPARE(readFile(staged), QByteArray("cached-bytes"));
        QVERIFY(!placeFile(cached, staged, &err));
        QVERIFY(QFile::remove(staged));
        QCOMPARE(readFile(cached), QByteArray("cached-bytes"));

        // Fresh batches survive the sweep on each drag; the sweep at startup removes all.
        const QString root = dir.filePath("drag");
        QVERIFY(QDir().mkpath(root + "/1-1"));
        QVERIFY(write(root + "/1-1/a.jpg", "x"));
        QCOMPARE(pruneStaging(root, 3600), 0);
        QVERIFY(QFileInfo::exists(root + "/1-1/a.jpg"));
        QCOMPARE(pruneStaging(root, 0), 1);
        QVERIFY(!QFileInfo::exists(root + "/1-1"));

        // Preview: the thumbnail, with a count badge in the accent colour only for several.
        const QColor accent("#22aa44");
        const auto accentPixels = [&](const QImage &img) {
            int n = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x)
                    n += img.pixelColor(x, y) == accent ? 1 : 0;
            return n;
        };
        const QImage single = composePreview(realJpeg, 1, accent, Qt::white, 2.0);
        QVERIFY(!single.isNull());
        QCOMPARE(single.devicePixelRatio(), 2.0);
        const QColor middle = single.pixelColor(single.width() / 2, single.height() / 2);
        QVERIFY2(middle.red() > 200 && middle.green() < 60 && middle.blue() < 60, qPrintable(middle.name()));
        QCOMPARE(accentPixels(single), 0);
        QVERIFY(accentPixels(composePreview(realJpeg, 3, accent, Qt::white, 2.0)) > 100);
        QVERIFY(!composePreview(QString(), 2, accent, Qt::white, 1.0).isNull());
    }

    // #155: an app that edits a dropped file in place must not change the cached original. A btrfs
    // reflink hides a shared inode, so this runs on tmpfs, which can hard-link but not reflink.
    void placedFileNeverSharesBytesWithCache() {
        using namespace chitra::dragout;
        QTemporaryDir dir(QStringLiteral("/dev/shm/chitra-test-XXXXXX"));
        if (!dir.isValid())
            QSKIP("needs a writable /dev/shm");
        const QString cached = dir.filePath("cached.bin");
        const QByteArray original(1024 * 1024, 'x');
        QVERIFY(write(cached, original));
        QVERIFY(QDir().mkpath(dir.filePath("stage")));
        const QString staged = dir.filePath("stage/IMG_1.jpg");
        QString err;

        QVERIFY2(placeFile(cached, staged, &err), qPrintable(err));
        struct stat st{};
        QCOMPARE(::stat(QFile::encodeName(staged).constData(), &st), 0);
        QCOMPARE(st.st_nlink, nlink_t(1));
        QCOMPARE(readFile(staged), original);
        QFile edit(staged);
        QVERIFY(edit.open(QIODevice::ReadWrite));
        QCOMPARE(edit.write("edited"), qint64(6));
        edit.close();
        QVERIFY(readFile(staged).startsWith("edited"));
        QCOMPARE(readFile(cached), original);

        // A copy that runs out of room (here: past the file size limit) leaves nothing behind.
        rlimit before{};
        QCOMPARE(getrlimit(RLIMIT_FSIZE, &before), 0);
        const auto oldHandler = std::signal(SIGXFSZ, SIG_IGN);
        const rlimit small{64 * 1024, before.rlim_max};
        QCOMPARE(setrlimit(RLIMIT_FSIZE, &small), 0);
        const bool placedTruncated = placeFile(cached, dir.filePath("stage/IMG_2.jpg"), &err);
        setrlimit(RLIMIT_FSIZE, &before);
        std::signal(SIGXFSZ, oldHandler);
        QVERIFY(!placedTruncated);
        QVERIFY(!err.isEmpty());
        QCOMPARE(QDir(dir.filePath("stage")).entryList(QDir::Files | QDir::Hidden), QStringList{"IMG_1.jpg"});
    }

    // #2: with iCloud sync offline, dragging an uncached photo says so instead of doing nothing.
    void backendDragOutOfflineSaysWhy() {
        QTemporaryDir dir;
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "a";
            a.filename = "IMG_0001.HEIC";
            a.captureEpochMs = 1760000010000LL;
            a.localDay = 20251009;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a}));
        }
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QCOMPARE(backend.totalCount(), 1);
        int launches = 0;
        backend.setDragLauncher([&](const QList<QUrl> &, const QImage &) { ++launches; });
        backend.beginDragOut(0);
        QTRY_COMPARE(backend.errorMessage(), QString("Photo not cached while offline."));
        QVERIFY(!backend.dragOutPreparing());
        backend.endDragGesture();
        QCOMPARE(launches, 0);
    }

    // Ctrl+C on a video puts the video file on the clipboard, not its poster frame,
    // downloading it first if needed.
    void backendCopyVideoPutsFileOnClipboard() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            const char *rows[][2] = {{"cached", "IMG_0001.MOV"}, {"remote", "IMG_0002.MOV"}};
            qint64 capture = 1760000010000LL;
            for (const auto &row : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = row[0];
                a.filename = row[1];
                a.flags = chitra::FlagVideo;
                a.captureEpochMs = capture--;
                a.localDay = 20251009;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("icloud|cached", chitra::CacheTier::Video, "mp4", "video-cached").isEmpty());
            // Both have a poster frame cached, which must not be what gets copied.
            QVERIFY(!cache.storeBytes("icloud|cached", chitra::CacheTier::Display, "jpg", "poster").isEmpty());
            QVERIFY(!cache.storeBytes("icloud|remote", chitra::CacheTier::Display, "jpg", "poster").isEmpty());
        }

        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'video':\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            rel = 'video/dd/ee/' + aid + '.mp4'\n"
            "            p = cache_dir / rel\n"
            "            p.parent.mkdir(parents=True, exist_ok=True)\n"
            "            p.write_bytes(('video-' + aid).encode())\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'video', 'cache_key': 'icloud|' + aid, 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 2);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        const auto copied = [] {
            const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
            if (!mime || mime->hasImage() || mime->urls().size() != 1)
                return QString();
            const QString path = mime->urls().first().toLocalFile();
            return QFileInfo(path).fileName() + "=" + QString::fromUtf8(readFile(path));
        };

        QGuiApplication::clipboard()->clear();
        backend.copyAssetToClipboard(0);
        QTRY_COMPARE(copied(), QString("IMG_0001.mp4=video-cached"));

        backend.copyAssetToClipboard(1);
        QTRY_COMPARE(copied(), QString("IMG_0002.mp4=video-remote"));
    }

    // #2 with a fake sidecar: a selection drag waits for its missing photo and goes out in grid
    // order under real, unique names; releasing early or a failed download never starts a drag.
    void backendDragOutDownloadsStagesAndRecovers() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            const char *rows[][2] = {{"a", "IMG_0001.HEIC"}, {"b", "IMG_0002.HEIC"}, {"c", "IMG_0001.HEIC"},
                                     {"slow", "IMG_0004.HEIC"}, {"bad", "IMG_0005.HEIC"}};
            qint64 capture = 1760000010000LL;
            for (const auto &row : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = row[0];
                a.filename = row[1];
                a.captureEpochMs = capture--;
                a.localDay = 20251009;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("icloud|a", chitra::CacheTier::Display, "jpg", "display-a").isEmpty());
            QVERIFY(!cache.storeBytes("icloud|c", chitra::CacheTier::Display, "jpg", "display-c").isEmpty());
        }

        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys, time\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'display':\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            if aid == 'bad':\n"
            "                emit({'event': 'asset_failed', 'asset_id': aid, 'tier': 'display', 'reason': 'CDN said no'})\n"
            "                continue\n"
            "            if aid == 'slow':\n"
            "                time.sleep(1.0)\n"
            "            rel = 'display/dd/ee/' + aid + '.jpg'\n"
            "            p = cache_dir / rel\n"
            "            p.parent.mkdir(parents=True, exist_ok=True)\n"
            "            p.write_bytes(('display-' + aid).encode())\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'display', 'cache_key': 'icloud|' + aid, 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 5);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        QList<QList<QUrl>> launched;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &preview) {
            QVERIFY(!preview.isNull());
            launched.push_back(urls);
        });
        const auto stagedFiles = [&](int drag) {
            QStringList out;
            for (const QUrl &url : launched.at(drag)) {
                const QString path = url.toLocalFile();
                if (!path.startsWith(backend.dragStagingRoot() + "/"))
                    out << QStringLiteral("unstaged:") + path;
                else
                    out << QFileInfo(path).fileName() + "=" + QString::fromUtf8(readFile(path));
            }
            return out;
        };

        // Pressing a selected tile drags the whole selection, once "b" has downloaded.
        backend.toggleSelected(0);
        backend.toggleSelected(1);
        backend.toggleSelected(2);
        backend.beginDragOut(1);
        QVERIFY(backend.dragOutPreparing());
        QCOMPARE(backend.dragOutCount(), 3);
        QTRY_COMPARE(launched.size(), 1);
        QVERIFY(!backend.dragOutPreparing());
        QCOMPARE(stagedFiles(0), QStringList({"IMG_0001.jpg=display-a", "IMG_0002.jpg=display-b",
                                              "IMG_0001_1.jpg=display-c"}));
        backend.endDragGesture(); // the release after the system drag ends changes nothing
        QVERIFY(!backend.noticeMessage().contains("Still downloading"));

        // An unselected tile drags only itself.
        backend.clearSelection();
        backend.beginDragOut(1);
        QTRY_COMPARE(launched.size(), 2);
        QCOMPARE(stagedFiles(1), QStringList({"IMG_0002.jpg=display-b"}));

        // Released while the files are being staged: no drag, and the copies are not kept.
        const auto batches = [&] {
            return QDir(backend.dragStagingRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        };
        const QStringList kept = batches();
        QCOMPARE(kept.size(), 2);
        backend.beginDragOut(1);
        backend.endDragGesture();
        QTest::qWait(300);
        QCOMPARE(launched.size(), 2);
        QTRY_COMPARE(batches(), kept);

        // Released before the download lands: a notice, and no drag when it does land.
        backend.clearNotice();
        backend.beginDragOut(3);
        QVERIFY(backend.dragOutPreparing());
        backend.endDragGesture();
        QVERIFY(!backend.dragOutPreparing());
        QVERIFY(backend.noticeMessage().contains("Still downloading"));
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("cache/display/dd/ee/slow.jpg")));
        QTest::qWait(300);
        QCOMPARE(launched.size(), 2);
        // It kept downloading, so the next drag of it goes out.
        backend.beginDragOut(3);
        QTRY_COMPARE(launched.size(), 3);
        QCOMPARE(stagedFiles(2), QStringList({"IMG_0004.jpg=display-slow"}));

        // A failed download shows its reason and leaves nothing waiting.
        backend.beginDragOut(4);
        QTRY_COMPARE(backend.errorMessage(), QString("CDN said no"));
        QVERIFY(!backend.dragOutPreparing());
        QTest::qWait(100);
        QCOMPARE(launched.size(), 3);

        // Select All drags the whole view less the photos taken out; one taken out drags only itself.
        backend.clearNotice();
        backend.selectAll();
        backend.toggleSelected(4); // "bad" never downloads
        backend.beginDragOut(1);
        QCOMPARE(backend.dragOutCount(), 4);
        QTRY_COMPARE(launched.size(), 4);
        QCOMPARE(stagedFiles(3), QStringList({"IMG_0001.jpg=display-a", "IMG_0002.jpg=display-b",
                                              "IMG_0001_1.jpg=display-c", "IMG_0004.jpg=display-slow"}));
        backend.endDragGesture();
        backend.toggleSelected(3);
        backend.beginDragOut(3);
        QTRY_COMPARE(launched.size(), 5);
        QCOMPARE(stagedFiles(4), QStringList({"IMG_0004.jpg=display-slow"}));
    }

    // #152: one export ends in one message that counts every photo, whatever order the cached
    // copies, downloads and failures finish in.
    void backendExportReportsOneResult() {
        ExportHarness h;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        // A failure, then successes.
        QString out = h.exportTo("one", {0, 1, 2});
        QCOMPARE(backend.noticeMessage(), QString("Downloading 2 originals for export…"));
        QTRY_COMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});
        QVERIFY(h.sidecar("fail a"));
        QTRY_VERIFY(backend.debugLogs().join('\n').contains("icloud|a original"));
        QCOMPARE(backend.errorMessage(), QString()); // still waiting for b
        QVERIFY(h.sidecar("ready b"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 2 of 3 photos. CDN said no"));
        QCOMPARE(filesIn(out), QStringList({"b.HEIC=original-b", "cached.HEIC=original-cached"}));

        // A success, then a failure. "a" can be tried again.
        out = h.exportTo("two", {3, 1});
        QVERIFY(h.sidecar("ready c"));
        QTRY_COMPARE(filesIn(out), QStringList{"c.HEIC=original-c"});
        QVERIFY(backend.errorMessage().isEmpty());
        QVERIFY(h.sidecar("fail a"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 1 of 2 photos. CDN said no"));

        // Every photo fails.
        h.exportTo("three", {1, 4});
        QVERIFY(h.sidecar("fail a"));
        QVERIFY(h.sidecar("fail d"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 0 of 2 photos. CDN said no"));

        // Every photo works.
        h.exportTo("four", {0, 4});
        QVERIFY(h.sidecar("ready d"));
        QTRY_COMPARE(backend.noticeMessage(), QString("Exported 2 photos"));
        QCOMPARE(backend.errorMessage(), QString());

        // One photo, by name.
        h.exportTo("five", {5});
        QVERIFY(h.sidecar("fail e"));
        QTRY_COMPARE(backend.errorMessage(), QString("Could not export single.heic. CDN said no"));
        out = h.exportTo("five", {5});
        QVERIFY(h.sidecar("ready e"));
        QTRY_COMPARE(backend.noticeMessage(), QString("Exported single.heic"));
        QCOMPARE(filesIn(out), QStringList{"single.heic=original-e"});

        // The folder goes away before the download lands.
        out = h.exportTo("six", {0, 6});
        QTRY_COMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});
        QVERIFY(QDir(out).removeRecursively());
        QVERIFY(h.sidecar("ready f"));
        QTRY_VERIFY2(backend.errorMessage().startsWith("Exported 1 of 2 photos. "), qPrintable(backend.errorMessage()));
    }

    void backendOverlappingExportsKeepTheirResults() {
        ExportHarness h;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        // The same photo in two exports: one download serves both.
        const QString one = h.exportTo("one", {1, 2});
        const QString two = h.exportTo("two", {1, 3});
        QVERIFY(h.sidecar("ready a"));
        QTRY_COMPARE(filesIn(one), QStringList{"a.HEIC=original-a"});
        QTRY_COMPARE(filesIn(two), QStringList{"a.HEIC=original-a"});
        // The second export's success must not hide the first one's failure.
        QVERIFY(h.sidecar("fail b"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 1 of 2 photos. CDN said no"));
        QVERIFY(h.sidecar("ready c"));
        QTRY_COMPARE(backend.errorMessage(),
                     QString("Exported 1 of 2 photos. CDN said no\nExported 2 photos"));

        // Dismissed is dismissed: a later success is a plain notice.
        backend.clearNotice();
        h.exportTo("three", {0, 1});
        QTRY_COMPARE(backend.noticeMessage(), QString("Exported 2 photos"));
        QCOMPARE(backend.errorMessage(), QString());

        // Into one folder, a name still being downloaded is taken.
        const QString shared = h.exportTo("shared", {4, 5});
        h.exportTo("shared", {4, 6});
        QVERIFY(h.sidecar("ready d"));
        QTRY_COMPARE(filesIn(shared), QStringList({"d.HEIC=original-d", "d_1.HEIC=original-d"}));
    }

    // #17: copies for other apps are private files of their own under the real name, and are
    // swept once nobody has touched them for a while. Nothing else in the shared root goes.
    void handoutCopiesArePrivateAndSweptByAge() {
        namespace handout = chitra::handout;
        QTemporaryDir dir(QStringLiteral("/dev/shm/chitra-test-XXXXXX")); // tmpfs: no reflinks to hide a shared inode
        if (!dir.isValid())
            QSKIP("needs a writable /dev/shm");
        const QString root = dir.filePath("root");
        QVERIFY(QDir().mkpath(root));
        const QString cached = dir.filePath("ab12.heic");
        QVERIFY(write(cached, "cached-bytes"));
        QVERIFY(QFile::setPermissions(cached, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::ReadOther));

        QString err;
        const QString first = handout::create(root, cached, "IMG 1; rm -rf $HOME.HEIC", &err);
        QVERIFY2(!first.isEmpty(), qPrintable(err));
        QCOMPARE(QFileInfo(first).fileName(), QString("IMG 1; rm -rf $HOME.HEIC"));
        QCOMPARE(readFile(first), QByteArray("cached-bytes"));
        struct stat st{};
        QCOMPARE(::stat(QFile::encodeName(first).constData(), &st), 0);
        QCOMPARE(st.st_nlink, nlink_t(1));
        QCOMPARE(st.st_mode & 0777, mode_t(0600));
        QCOMPARE(::stat(QFile::encodeName(QFileInfo(first).path()).constData(), &st), 0);
        QCOMPARE(st.st_mode & 0777, mode_t(0700));

        // The same photo again is another file; changing or deleting one leaves the rest alone.
        const QString second = handout::create(root, cached, "IMG 1; rm -rf $HOME.HEIC", &err);
        QVERIFY(second != first);
        QVERIFY(write(first, "edited"));
        QVERIFY(QFile::remove(second));
        QCOMPARE(readFile(cached), QByteArray("cached-bytes"));

        // A JPEG that iCloud named .HEIC opens as what it is.
        const QString jpeg = dir.filePath("cd34.heic");
        QVERIFY(write(jpeg, "\xFF\xD8\xFF\xE0jpeg"));
        const QString renamed = handout::create(root, jpeg, "IMG_2.HEIC", &err);
        QCOMPARE(QFileInfo(renamed).fileName(), QString("IMG_2.jpg"));

        // A failed copy says why and leaves nothing.
        const auto count = [&] { return QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(); };
        QCOMPARE(count(), 3);
        QVERIFY(handout::create(root, dir.filePath("gone.heic"), "gone.heic", &err).isEmpty());
        QVERIFY(!err.isEmpty());
        QCOMPARE(count(), 3);
        handout::remove(second);
        QCOMPARE(count(), 2);

        // Age counts from the last change to the file, also one made in place: "first" was
        // edited a moment ago in an old directory.
        const auto age = [](const QString &path, qint64 hours) {
            const time_t then = QDateTime::currentSecsSinceEpoch() - hours * 3600;
            const timespec times[2] = {{then, 0}, {then, 0}};
            return ::utimensat(AT_FDCWD, QFile::encodeName(path).constData(), times, 0) == 0;
        };
        const QString other = root + "/someone-elses";
        const QString outside = dir.filePath("outside");
        QVERIFY(QDir().mkpath(other) && QDir().mkpath(outside) && write(outside + "/keep", "keep"));
        QVERIFY(QFile::link(outside, root + "/chitra-open-link"));
        QVERIFY(age(other, 100) && age(outside, 100));
        QVERIFY(age(QFileInfo(first).path(), 100));
        QVERIFY(age(renamed, 23) && age(QFileInfo(renamed).path(), 23));
        QCOMPARE(handout::prune(root), 0);
        QVERIFY(age(renamed, 25) && age(QFileInfo(renamed).path(), 25));
        QCOMPARE(handout::prune(root), 1);
        QVERIFY(!QFileInfo::exists(renamed));
        QCOMPARE(readFile(first), QByteArray("edited"));
        QVERIFY(QFileInfo::exists(other));
        QCOMPARE(readFile(outside + "/keep"), QByteArray("keep"));
    }

    // #17: Open with… gives the desktop's app chooser a copy of exactly the photo asked for.
    // Cancelling is silent; errors say why and the next try works.
    void openWithHandsTheOriginalToTheAppChooser() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        FakePortal portal(service);
        QVERIFY(portal.start());
        ExportHarness h;
        h.portalService = service;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;
        const auto copies = [&] {
            return QDir(h.dir.filePath("handout")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size();
        };
        const auto cachedBytes = [&] {
            chitra::CatalogDb db(h.dir.filePath("data/catalog.db"));
            if (!db.open())
                return QByteArray();
            chitra::CacheManager cache(&db, h.dir.filePath("cache"));
            return readFile(cache.lookupPath("icloud|cached", chitra::CacheTier::Original, false));
        };

        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 1);
        const FakePortal::Opened opened = portal.opened().at(0);
        QCOMPARE(QFileInfo(opened.path).fileName(), QString("cached.HEIC"));
        QCOMPARE(opened.bytes, QByteArray("original-cached"));
        QCOMPARE(opened.options.value("ask").toBool(), true);
        QVERIFY(!opened.writable);
        QVERIFY(opened.path.startsWith(h.dir.filePath("handout/")));
        // The other app edits, then deletes, its file.
        QVERIFY(write(opened.path, "edited by another app"));
        QCOMPARE(cachedBytes(), QByteArray("original-cached"));
        QVERIFY(QFile::remove(opened.path));
        QCOMPARE(cachedBytes(), QByteArray("original-cached"));
        QCOMPARE(copies(), 1); // only age removes what an app was given

        // Cancelled: no message, no copy left.
        portal.openResponse = 1;
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 2);
        QTRY_COMPARE(copies(), 1);
        QCOMPARE(backend.errorMessage(), QString());
        QCOMPARE(backend.noticeMessage(), QString());

        // The chooser fails, then the call itself; then it works again.
        portal.openResponse = 2;
        backend.openWith(0);
        QTRY_COMPARE(backend.errorMessage(), QString("Could not open cached.HEIC. The desktop's app chooser failed."));
        portal.openError = "Out of patience";
        backend.openWith(0);
        QTRY_COMPARE(backend.errorMessage(), QString("Could not open cached.HEIC. Out of patience"));
        QTRY_COMPARE(copies(), 1);
        portal.openError.clear();
        portal.openResponse = 0;
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 4);
        QCOMPARE(backend.errorMessage(), QString()); // the old failure is answered
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-cached"));

        // Not downloaded yet: fetched first. A failed download says so; trying again works.
        backend.openWith(1);
        QCOMPARE(backend.noticeMessage(), QString("Downloading original to open it…"));
        QVERIFY(h.sidecar("fail a"));
        QTRY_COMPARE(backend.errorMessage(), QString("Could not open a.HEIC. CDN said no"));
        backend.openWith(1);
        QVERIFY(h.sidecar("ready a"));
        QTRY_COMPARE(portal.opened().size(), 5);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-a"));
        QCOMPARE(QFileInfo(portal.opened().last().path).fileName(), QString("a.HEIC"));

        // The newest request wins over one still downloading, and over an open chooser.
        portal.holdOpen = true;
        backend.openWith(2);
        backend.openWith(3);
        QVERIFY(h.sidecar("ready b"));
        QVERIFY(h.sidecar("ready c"));
        QTRY_COMPARE(portal.opened().size(), 6);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-c"));
        const QString earlier = portal.opened().last().path;
        const int closed = int(portal.closed().size());
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 7);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-cached"));
        QTRY_COMPARE(portal.closed().size(), closed + 1);
        // An app may have been chosen just before, with the portal's answer still on its way:
        // its copy must not vanish.
        QCOMPARE(readFile(earlier), QByteArray("original-c"));

        // Pressed again and again: one chooser, for the last one, and no pile of copies.
        const auto before = copies();
        for (int i = 0; i < 20; ++i)
            backend.openWith(i % 2);
        QTRY_COMPARE(portal.opened().size(), 8);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-a"));
        QTRY_COMPARE(copies(), before + 1);

        // The portal dies with the chooser open.
        backend.clearNotice();
        portal.stop();
        QTRY_COMPARE(backend.errorMessage(), QString("Could not open a.HEIC. The desktop's app chooser failed."));
    }

    // #17: a download that can't arrive ends with a message instead of a wait, and works after
    // signing in again.
    void openWithOfflineSaysWhyAndRecovers() {
        const QString gone = "Could not open a.HEIC. iCloud is offline or signed out.";
        QList<QUrl> opened;
        ExportHarness h;
        h.openUrl = [&](const QUrl &url) { opened << url; return true; };
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        backend.openWith(1);
        QVERIFY(h.sidecar("auth session_expired"));
        QTRY_COMPARE(backend.errorMessage(), gone);
        backend.clearNotice();
        backend.openWith(1);
        QCOMPARE(backend.errorMessage(), gone);
        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        backend.openWith(1);
        QVERIFY(h.sidecar("ready a"));
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(readFile(opened.at(0).toLocalFile()), QByteArray("original-a"));

        // The sidecar crashes while it downloads: nothing opens when it is back.
        backend.openWith(2);
        QVERIFY(h.sidecar("crash now"));
        QVERIFY(h.waitForAuth("offline"));
        QVERIFY(!backend.errorMessage().isEmpty());
        QCOMPARE(opened.size(), 1);
    }

    // #17: without an app chooser the copy goes to the default app, and says so; with neither,
    // the message says what to install.
    void openWithoutAnAppChooserUsesTheDefaultApp() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QList<QUrl> opened;
        bool openerWorks = true;
        ExportHarness h;
        h.portalService = service;
        h.openUrl = [&](const QUrl &url) { opened << url; return openerWorks; };
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;
        const QString sent = "No app chooser is available, so cached.HEIC was sent to its default app.";

        // No portal at all.
        backend.openWith(0);
        QTRY_COMPARE(backend.noticeMessage(), sent);
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.at(0).fileName(), QString("cached.HEIC"));
        QCOMPARE(readFile(opened.at(0).toLocalFile()), QByteArray("original-cached"));

        // A portal without an app chooser for this desktop.
        FakePortal portal(service);
        portal.appChooser = false;
        QVERIFY(portal.start());
        backend.clearNotice();
        backend.openWith(0);
        QTRY_COMPARE(backend.noticeMessage(), sent);
        QCOMPARE(opened.size(), 2);

        openerWorks = false;
        backend.openWith(0);
        QTRY_VERIFY2(backend.errorMessage().contains("xdg-desktop-portal-gtk"), qPrintable(backend.errorMessage()));
        QTRY_VERIFY(!QFileInfo::exists(opened.last().toLocalFile()));

        // A backend is installed: the chooser opens without restarting the app.
        portal.appChooser = true;
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 1);
        QCOMPARE(opened.size(), 3);
    }

    // Downloads that can no longer arrive end the export instead of leaving it waiting.
    void backendExportFinishesWhenICloudGoesAway() {
        const QString gone = "iCloud is offline or signed out.";
        ExportHarness h;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        QString out = h.exportTo("expired", {0, 1});
        QTRY_COMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});
        QVERIFY(h.sidecar("auth session_expired"));
        QTRY_COMPARE(backend.errorMessage(), "Exported 1 of 2 photos. " + gone);
        QCOMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});

        // Started while signed out: the sidecar would queue it until the next sign-in.
        h.exportTo("still-expired", {0, 1});
        QTRY_COMPARE(backend.errorMessage(), "Exported 1 of 2 photos. " + gone);
        h.exportTo("still-expired-single", {1});
        QTRY_COMPARE(backend.errorMessage(), "Could not export single.heic. " + gone);

        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        h.exportTo("signed-out", {1, 2});
        backend.signOut();
        QTRY_COMPARE(backend.errorMessage(), "Exported 0 of 2 photos. " + gone);

        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        h.exportTo("crashed", {1, 2});
        QVERIFY(h.sidecar("crash now"));
        QVERIFY(h.waitForAuth("offline"));
        QTRY_VERIFY2(backend.errorMessage().contains("iCloud sync stopped unexpectedly"), qPrintable(backend.errorMessage()));
        QVERIFY2(backend.errorMessage().startsWith("Exported 0 of 2 photos. " + gone), qPrintable(backend.errorMessage()));
    }

    // F0.4: config.toml, read with the environment over the file over the defaults.
    void configPrecedenceIsEnvironmentThenFileThenDefault() {
        namespace config = chitra::config;
        const QByteArray saved = qgetenv("CHITRA_ICLOUD_WRITES");
        qunsetenv("CHITRA_ICLOUD_WRITES");

        // F0.6: icloud.writes is on unless something turns it off.
        config::Values v = config::resolve(QString());
        QVERIFY(v.warnings.isEmpty());
        QCOMPARE(v.value("icloud.writes"), QVariant(true));
        QCOMPARE(v.value("cache.prepare_previews"), QVariant(true));
        QCOMPARE(v.value("viewer.videos_start_muted"), QVariant(false));
        QVERIFY(v.value("cache.limit_gb").isNull()); // Auto

        const QString text = "# mine\n[icloud]\nwrites = false\n";
        v = config::resolve(text);
        QVERIFY2(v.warnings.isEmpty(), qPrintable(v.warnings.join('\n')));
        QCOMPARE(v.value("icloud.writes"), QVariant(false));

        qputenv("CHITRA_ICLOUD_WRITES", "on");
        QCOMPARE(config::resolve(text).value("icloud.writes"), QVariant(true));
        qputenv("CHITRA_ICLOUD_WRITES", "0");
        QCOMPARE(config::resolve(QString()).value("icloud.writes"), QVariant(false));
        qputenv("CHITRA_ICLOUD_WRITES", "");
        QCOMPARE(config::resolve(text).value("icloud.writes"), QVariant(false)); // empty doesn't count

        if (saved.isNull())
            qunsetenv("CHITRA_ICLOUD_WRITES");
        else
            qputenv("CHITRA_ICLOUD_WRITES", saved);
    }

    // #282: grid.default_view is the view a new Backend starts in (before any catalog load),
    // today's "days" when unset or invalid; the environment wins; changing it in the app
    // leaves the open view alone; reset goes back to "days" for the next start.
    void gridDefaultViewDecidesTheStartingView() {
        namespace config = chitra::config;
        const QByteArray savedEnv = qgetenv("CHITRA_GRID_VIEW");
        qunsetenv("CHITRA_GRID_VIEW");
        const auto restoreEnv = qScopeGuard([&] {
            if (!savedEnv.isNull())
                qputenv("CHITRA_GRID_VIEW", savedEnv);
        });
        const config::Setting *setting = config::find("grid.default_view");
        QVERIFY(setting && setting->type == config::Type::Choice);
        QCOMPARE(setting->choices, QStringList({"years", "months", "days", "all"}));
        QCOMPARE(setting->defaultValue, QVariant("days"));
        QVERIFY(config::defaultsText().contains("CHITRA_GRID_VIEW"));

        const auto startsIn = [&](const char *toml) {
            QTemporaryDir dir;
            auto opts = backendOptions(dir);
            if (!QDir().mkpath(opts.dataDir) || (toml && !writeConfig(opts, toml)))
                return QString("setup failed");
            chitra::Backend backend(opts, new FakeFilePicker);
            const QString view = backend.gridGranularity();
            if (backend.rowModel()->denseMode() != (view == "all"))
                return QString("dense mode out of step with ") + view;
            return view;
        };
        QCOMPARE(startsIn(nullptr), QString("days"));
        for (const char *view : {"years", "months", "days", "all"})
            QCOMPARE(startsIn(qPrintable(QString("[grid]\ndefault_view = \"%1\"\n").arg(view))), QString(view));
        QCOMPARE(startsIn("[grid]\ndefault_view = \"weeks\"\n"), QString("days"));
        QCOMPARE(startsIn("[grid]\ndefault_view = 3\n"), QString("days"));

        qputenv("CHITRA_GRID_VIEW", "Months ");
        QCOMPARE(startsIn("[grid]\ndefault_view = \"all\"\n"), QString("months"));
        qunsetenv("CHITRA_GRID_VIEW");

        // Settings changes never move the open view; reset restores the default for next time.
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(writeConfig(opts, "[grid]\ndefault_view = \"all\"\n"));
        {
            chitra::Backend backend(opts, new FakeFilePicker);
            QCOMPARE(backend.gridGranularity(), QString("all"));
            backend.setSetting("grid.default_view", QVariant());
            QTRY_VERIFY(!readFile(dir.filePath("config/chitra/config.toml")).contains("default_view"));
            QCOMPARE(backend.gridGranularity(), QString("all"));
            backend.setGridGranularity("years"); // a key press: never written back
            QTest::qWait(300);
            QVERIFY(!readFile(dir.filePath("config/chitra/config.toml")).contains("years"));
        }
        QCOMPARE(chitra::Backend(opts, new FakeFilePicker).gridGranularity(), QString("days"));
    }

    // #283: a choice setting accepts only its listed words, from config.toml and the
    // environment, and a wrong one warns and keeps the default.
    void configChoiceSettingsValidateTheirWords() {
        namespace config = chitra::config;
        const QByteArray saved = qgetenv("CHITRA_DRAG_FORMAT");
        qunsetenv("CHITRA_DRAG_FORMAT");

        const config::Setting *drag = config::find("drag.format");
        QVERIFY(drag && drag->type == config::Type::Choice);
        QCOMPARE(drag->choices, QStringList({"auto", "jpeg", "original"}));
        QCOMPARE(config::resolve(QString()).value("drag.format"), QVariant("auto"));
        QCOMPARE(config::resolve("[drag]\nformat = \"original\"\n").value("drag.format"), QVariant("original"));

        for (const char *bad : {"[drag]\nformat = \"png\"\n", "[drag]\nformat = \"JPEG\"\n", "[drag]\nformat = 1\n",
                                "[drag]\nformat = true\n"}) {
            const config::Values v = config::resolve(bad);
            QCOMPARE(v.value("drag.format"), QVariant("auto"));
            QCOMPARE(v.warnings.size(), 1);
            QVERIFY2(v.warnings.first().contains("drag.format must be one of auto, jpeg, original; using the default"),
                     qPrintable(v.warnings.first()));
            QVERIFY(v.warnings.first().contains("line 2"));
        }

        // The environment wins over the file, and a bad word is ignored with a warning.
        qputenv("CHITRA_DRAG_FORMAT", "jpeg");
        QCOMPARE(config::resolve("[drag]\nformat = \"original\"\n").value("drag.format"), QVariant("jpeg"));
        qputenv("CHITRA_DRAG_FORMAT", "gif");
        config::Values v = config::resolve("[drag]\nformat = \"original\"\n");
        QCOMPARE(v.value("drag.format"), QVariant("original"));
        QVERIFY(v.warnings.join('\n').contains("CHITRA_DRAG_FORMAT must be one of"));
        QVERIFY(!config::setByEnvironment(*drag)); // nothing usable in it, so nothing is locked
        {
            QTemporaryDir dir;
            chitra::Backend backend(backendOptions(dir), new FakeFilePicker);
            const auto lockedBy = [&] {
                for (const QVariant &entry : backend.settings())
                    if (entry.toMap().value("id") == "drag.format")
                        return entry.toMap().value("lockedBy").toString();
                return QStringLiteral("missing");
            };
            QCOMPARE(lockedBy(), QString());
            backend.setSetting("drag.format", "jpeg"); // not refused as locked
            QTRY_VERIFY(readFile(dir.filePath("config/chitra/config.toml")).contains("format = \"jpeg\""));
            qputenv("CHITRA_DRAG_FORMAT", "ORIGINAL ");
            QVERIFY(config::setByEnvironment(*drag));
            QCOMPARE(lockedBy(), QString("CHITRA_DRAG_FORMAT"));
            QCOMPARE(config::resolve(QString()).value("drag.format"), QVariant("original"));
        }
        if (saved.isNull())
            qunsetenv("CHITRA_DRAG_FORMAT");
        else
            qputenv("CHITRA_DRAG_FORMAT", saved);

        // Saving writes a quoted word; the default removes the line again.
        QString text = config::withValue(QString(), "drag.format", QVariant("jpeg"));
        QCOMPARE(text, QString("[drag]\nformat = \"jpeg\"\n"));
        QCOMPARE(config::resolve(text).value("drag.format"), QVariant("jpeg"));
        text = config::withValue(text, "drag.format", QVariant("original"));
        QCOMPARE(text, QString("[drag]\nformat = \"original\"\n"));
        QVERIFY(!config::withValue(text, "drag.format", QVariant("auto")).contains("format"));
        QVERIFY(config::defaultsText().contains("\n#format = \"auto\"\n"));
    }

    // #270: `chitra config --print-defaults`. The text may be left in place as config.toml
    // (#279), so as printed it sets nothing, and with its setting lines uncommented it
    // sets every setting to its default.
    void configDefaultsTextListsEverySettingCommentedOut() {
        namespace config = chitra::config;
        const QByteArray saved = qgetenv("CHITRA_ICLOUD_WRITES");
        qunsetenv("CHITRA_ICLOUD_WRITES");

        const QString text = config::defaultsText();
        for (const config::Setting &setting : config::schema()) {
            const QString key = setting.id.mid(setting.id.indexOf('.') + 1);
            QVERIFY2(text.contains(QStringLiteral("\n#%1 = ").arg(key)), qPrintable(setting.id));
            QVERIFY2(text.contains(QStringLiteral("[%1]\n").arg(setting.id.left(setting.id.indexOf('.')))),
                     qPrintable(setting.id));
            if (setting.env)
                QVERIFY2(text.contains(QString::fromLatin1(setting.env)), qPrintable(setting.id));
            QVERIFY2(setting.help, qPrintable(setting.id + " has no help text"));
            QVERIFY2(text.contains(QString::fromUtf8(setting.help)), qPrintable(setting.id));
        }

        // As printed: no setting, no warning.
        config::Values v = config::resolve(text);
        QVERIFY2(v.warnings.isEmpty(), qPrintable(v.warnings.join('\n')));
        QVERIFY(!v.readFailed);
        QCOMPARE(v.values, config::resolve(QString()).values);

        // Setting lines uncommented: every setting is in the file, at its default.
        QStringList lines;
        int uncommented = 0;
        static const QRegularExpression settingLine(QStringLiteral("^#(\\w+ = .*)$"));
        for (const QString &line : text.split('\n')) {
            const auto m = settingLine.match(line);
            lines << (m.hasMatch() ? m.captured(1) : line);
            uncommented += m.hasMatch();
        }
        QCOMPARE(uncommented, int(config::schema().size()));
        v = config::resolve(lines.join('\n'));
        QVERIFY2(v.warnings.isEmpty(), qPrintable(v.warnings.join('\n')));
        for (const config::Setting &setting : config::schema()) {
            if (setting.defaultValue.isNull()) // Auto: the line says 0, which means Auto
                QVERIFY2(!chitra::cachelimit::fixedBytes(v.value(setting.id)).has_value(), qPrintable(setting.id));
            else
                QCOMPARE(v.value(setting.id), setting.defaultValue);
        }

        // Preferences can still change a setting in the file as printed.
        const QString saved1 = config::withValue(text, "icloud.writes", false);
        QCOMPARE(config::resolve(saved1).value("icloud.writes"), QVariant(false));
        QVERIFY(config::resolve(saved1).warnings.isEmpty());

        if (saved.isNull())
            qunsetenv("CHITRA_ICLOUD_WRITES");
        else
            qputenv("CHITRA_ICLOUD_WRITES", saved);
    }

    // toml++ owns TOML syntax (Q31); these pin what Chitra does with what it reads. A
    // value of the wrong type or a setting Chitra doesn't have is a warning naming the
    // line, and that setting keeps its default while the rest still apply. A syntax error
    // means nothing in the file is used, and the read says so.
    void configReadsTomlAndWarnsAboutWhatItCantUse() {
        namespace config = chitra::config;
        // Any way TOML spells the same settings reads the same; CRLF line ends too.
        const QString good =
            "# Chitra settings\n"
            "cache.prepare_previews = false # dotted keys\n"
            "cache.limit_gb = 1_000\n"
            "icloud = { \"writes\" = false } # an inline table, a quoted key\n";
        for (const QString &text : {good, QString(good).replace("\n", "\r\n")}) {
            const config::Values v = config::resolve(text);
            QVERIFY2(v.warnings.isEmpty() && !v.readFailed, qPrintable(v.warnings.join('\n')));
            QCOMPARE(v.value("cache.prepare_previews"), QVariant(false));
            QCOMPARE(v.value("cache.limit_gb").toDouble(), 1000.0);
            QCOMPARE(v.value("icloud.writes"), QVariant(false));
        }
        QCOMPARE(chitra::cachelimit::fixedBytes(2.5), std::optional<qint64>(qint64(2.5 * chitra::cachelimit::kGiB)));

        const QString mistakes =
            "[icloud]\n"
            "writes = \"true\"\n" // 2: a string, not true or false
            "write = true\n" // 3: a typo
            "[cache]\n"
            "prepare_previews = false\n" // 5: still applies
            "limit_gb = -1\n" // 6: below the minimum
            "[[presets]]\n" // 7: not something Chitra reads
            "name = \"x\"\n"
            "[map]\n"
            "tiles_enabled = false\n"; // 10: not a setting (any more)
        config::Values v = config::resolve(mistakes);
        QVERIFY(!v.readFailed);
        QCOMPARE(v.value("cache.prepare_previews"), QVariant(false));
        QVERIFY(v.value("cache.limit_gb").isNull());
        QCOMPARE(v.value("icloud.writes"), QVariant(false)); // fails closed, not the default
        QStringList lines;
        for (const QString &w : v.warnings)
            lines << w.section(':', 0, 0);
        QCOMPARE(lines, QStringList({"config.toml line 2", "config.toml line 3", "config.toml line 6",
                                     "config.toml line 7", "config.toml line 10"}));
        QVERIFY2(v.warnings.at(0).contains("icloud.writes must be true or false; read as false"), qPrintable(v.warnings.at(0)));
        QVERIFY2(v.warnings.at(1).contains("unknown setting icloud.write"), qPrintable(v.warnings.at(1)));
        QVERIFY2(v.warnings.at(2).contains("must be at least 0"), qPrintable(v.warnings.at(2)));
        QVERIFY2(v.warnings.at(4).contains("unknown setting map.tiles_enabled"), qPrintable(v.warnings.at(4)));
        QCOMPARE(config::resolve("[cache]\nlimit_gb = \"20\"\n").value("cache.limit_gb"), QVariant());
        QCOMPARE(config::resolve("[cache]\nlimit_gb = nan\n").value("cache.limit_gb"), QVariant());
        // The slideshow interval has a ceiling too, the one Preferences offers.
        v = config::resolve("[slideshow]\ninterval_s = 601\n");
        QCOMPARE(v.value("slideshow.interval_s"), QVariant(5.0));
        QVERIFY(v.warnings.size() == 1 && v.warnings.first().contains("slideshow.interval_s must be at most 600"));
        QCOMPARE(config::resolve("[slideshow]\ninterval_s = 600\n").value("slideshow.interval_s"), QVariant(600.0));

        // A syntax error: nothing in the file is used, and the read failed.
        // An [icloud] Chitra can't read as a table may hold writes = false too.
        v = config::resolve("[[icloud]]\nwrites = false\n");
        QCOMPARE(v.value("icloud.writes"), QVariant(false));
        QCOMPARE(v.warnings.size(), 1);

        // iCloud writes fail closed: the file may have turned them off.
        v = config::resolve("[icloud]\nwrites = true\n[cache]\nlimit_gb = 2 GB\n");
        QVERIFY(v.readFailed);
        QCOMPARE(v.value("icloud.writes"), QVariant(false));
        QCOMPARE(v.value("cache.prepare_previews"), QVariant(true)); // the rest: defaults
        QCOMPARE(v.warnings.size(), 1);
        QVERIFY2(v.warnings.first().startsWith("config.toml line 4:"), qPrintable(v.warnings.first()));
    }

    // Saving from the app changes one line and keeps everything else the user wrote.
    void configSavesOnlyTheChangedLine() {
        namespace config = chitra::config;
        const QString text =
            "# My Chitra\n"
            "[cache]   # the cache\n"
            "prepare_previews=false   # off on the train\n"
            "\n"
            "# writes\n"
            "[icloud]\n"
            "writes = true\n";
        QString out = config::withValue(text, "cache.prepare_previews", false);
        QCOMPARE(out, text); // no change, not even formatting
        out = config::withValue(text, "cache.limit_gb", 20.0);
        QCOMPARE(out, QString(text).replace("# off on the train\n", "# off on the train\nlimit_gb = 20\n"));
        out = config::withValue(out, "cache.limit_gb", 0.5);
        QVERIFY(out.contains("limit_gb = 0.5\n"));
        out = config::withValue(out, "cache.limit_gb", QVariant()); // Auto: back to the default
        QCOMPARE(out, text);
        out = config::withValue(text, "cache.prepare_previews", true); // the default removes the line
        QCOMPARE(out, QString(text).remove("prepare_previews=false   # off on the train\n"));
        // Dotted keys made the table: another dotted key joins them, not a [cache] header.
        out = config::withValue("cache.prepare_previews = false\n\n[icloud]\nwrites = true\n", "cache.limit_gb", 2.0);
        QCOMPARE(out, QString("cache.prepare_previews = false\ncache.limit_gb = 2\n\n[icloud]\nwrites = true\n"));
        out = config::withValue("# just a comment", "icloud.writes", false);
        QCOMPARE(out, QString("# just a comment\n\n[icloud]\nwrites = false\n"));
        // A value of the wrong type is replaced in place, keeping the comment after it.
        out = config::withValue("[cache]\nlimit_gb = \"lots\" # hmm\n", "cache.limit_gb", 5.0);
        QCOMPARE(out, QString("[cache]\nlimit_gb = 5 # hmm\n"));
        // A value spanning lines is replaced whole, and a new line never lands inside one.
        out = config::withValue("[cache]\nprepare_previews = \"\"\"\nno\n\"\"\" # hmm\n", "cache.prepare_previews", false);
        QCOMPARE(out, QString("[cache]\nprepare_previews = false # hmm\n"));
        out = config::withValue("[cache]\nnotes = \"\"\"\nhi\n\"\"\"\n", "cache.prepare_previews", false);
        QCOMPARE(out, QString("[cache]\nnotes = \"\"\"\nhi\n\"\"\"\nprepare_previews = false\n"));
        // Non-ASCII text before a value keeps its place (toml++ counts code points).
        out = config::withValue("[cache] # caché 😀\nlimit_gb = 3 # 😀😀\n", "cache.limit_gb", 4.0);
        QCOMPARE(out, QString("[cache] # caché 😀\nlimit_gb = 4 # 😀😀\n"));
        // What Chitra can't safely edit comes back unchanged, so the writer refuses it: a
        // file with a syntax error, or a value already named like the table.
        for (const char *refused : {"[cache]\nlimit_gb = 2 GB\n", "cache = { prepare_previews = false }\n",
                                    "cache = 1\n"}) {
            QCOMPARE(config::withValue(refused, "cache.limit_gb", 5.0), QString(refused));
            QCOMPARE(config::withValue(refused, "cache.prepare_previews", true), QString(refused));
        }
    }

    // The writer saves through a temporary file and rename: a save that fails leaves the
    // previous file whole, and a symlinked config.toml (dotfiles) keeps its link.
    void configWriterKeepsTheFileWholeAndFollowsSymlinks() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        const QString dotfiles = dir.filePath("dotfiles/chitra.toml");
        QVERIFY(QDir().mkpath(dir.filePath("dotfiles")) && QDir().mkpath(dir.filePath("config/chitra")));
        const QByteArray original = "# synced between machines\n";
        { QFile f(dotfiles); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(original); }
        const QString path = dir.filePath("config/chitra/config.toml");
        QVERIFY(QFile::link(dotfiles, path));

        config::Writer writer(path, QString());
        writer.set("cache.limit_gb", 3.0);
        writer.set("cache.limit_gb", 4.0); // the newest value wins
        QVERIFY(writer.flush());
        QVERIFY(QFileInfo(path).isSymLink());
        QCOMPARE(config::readText(dotfiles), QString(original) + "\n[cache]\nlimit_gb = 4\n");

        // The target's directory turns read-only: the save fails and says so, nothing changes.
        QVERIFY(QFile::setPermissions(dir.filePath("dotfiles"), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        writer.set("icloud.writes", false);
        QString error;
        QVERIFY(!writer.flush(&error));
        QVERIFY2(error.contains("Couldn't save"), qPrintable(error));
        QVERIFY(QFile::setPermissions(dir.filePath("dotfiles"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QCOMPARE(config::readText(dotfiles), QString(original) + "\n[cache]\nlimit_gb = 4\n");
        // The failed choice isn't dropped: the next save carries it.
        QVERIFY(writer.flush());
        QCOMPARE(config::readText(dotfiles), QString(original) + "\n[cache]\nlimit_gb = 4\n\n[icloud]\nwrites = false\n");

        // A writes value the writer can't replace (inline tables are left alone) reads as
        // false: turning writes on can't be saved there, so the save says so.
        {
            const QString inlineTable = dir.filePath("inline.toml");
            QVERIFY(write(inlineTable, "icloud = { writes = \"false\" }\n"));
            config::Writer inlineWriter(inlineTable, QString());
            inlineWriter.set("icloud.writes", true);
            QVERIFY(!inlineWriter.flush());
            QCOMPARE(config::readText(inlineTable), QString("icloud = { writes = \"false\" }\n"));
        }

        // A file with a syntax error is never edited: the save is refused and waits.
        const QByteArray unfinished = "[map]\nnotes = \"\"\"\nnot closed\n";
        { QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate)); f.write(unfinished); }
        writer.set("cache.limit_gb", 8.0);
        QVERIFY(!writer.flush(&error));
        QVERIFY2(error.contains("can't safely edit"), qPrintable(error));
        QCOMPARE(config::readText(path), QString(unfinished));

        // A choice that couldn't be saved yet still counts when the file is read again.
        { QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate)); f.write("[cache]\nlimit_gb = 4\n"); }
        QVERIFY(QFile::setPermissions(dir.filePath("dotfiles"), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        writer.set("cache.limit_gb", 9.0);
        QCOMPARE(writer.reload().value("cache.limit_gb").toDouble(), 9.0);
        QVERIFY(QFile::setPermissions(dir.filePath("dotfiles"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QCOMPARE(writer.reload().value("cache.limit_gb").toDouble(), 9.0); // and now it's saved
        QCOMPARE(config::readText(path), QString("[cache]\nlimit_gb = 9\n"));
    }

    // Only a file that is really missing reads as "no settings": one that can't be reached
    // or decoded is a read failure, which is never saved over.
    void configReadFailuresAreNeverEmptyFiles() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        QString error;
        QCOMPARE(config::readText(dir.filePath("none.toml"), &error), QString());
        QVERIFY(error.isEmpty());
        QVERIFY(QFile::link(dir.filePath("gone.toml"), dir.filePath("link.toml")));
        config::readText(dir.filePath("link.toml"), &error); // a link to nothing
        QVERIFY(!error.isEmpty());
        error.clear();
        QVERIFY(QDir().mkpath(dir.filePath("closed")));
        QVERIFY(write(dir.filePath("closed/config.toml"), "[cache]\nlimit_gb = 9\n"));
        QVERIFY(QFile::setPermissions(dir.filePath("closed"), QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        config::readText(dir.filePath("closed/config.toml"), &error);
        QVERIFY(QFile::setPermissions(dir.filePath("closed"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY2(error.contains("can't be opened"), qPrintable(error));
        error.clear();
        // The same for a folder further up ($XDG_CONFIG_HOME itself): both levels look missing.
        QVERIFY(QDir().mkpath(dir.filePath("home/chitra")));
        QVERIFY(write(dir.filePath("home/chitra/config.toml"), "[cache]\nlimit_gb = 9\n"));
        QVERIFY(QFile::setPermissions(dir.filePath("home"), QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        config::readText(dir.filePath("home/chitra/config.toml"), &error);
        QVERIFY(QFile::setPermissions(dir.filePath("home"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY2(error.contains("can't be opened"), qPrintable(error));
        error.clear();
        config::readText(dir.filePath("none/deeper/config.toml"), &error); // missing all the way up
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(write(dir.filePath("latin1.toml"), "# caf\xe9\n[cache]\nlimit_gb = 9\n"));
        config::readText(dir.filePath("latin1.toml"), &error);
        QVERIFY2(error.contains("UTF-8"), qPrintable(error));
        const config::Values v = config::load(dir.filePath("latin1.toml"), QString());
        QVERIFY(v.readFailed);
        // A character cut off at the very end is not UTF-8 either, not a shorter file.
        error.clear();
        QVERIFY(write(dir.filePath("cut.toml"), "[cache]\nlimit_gb = 9\n# caf\xc3"));
        QVERIFY(config::readText(dir.filePath("cut.toml"), &error).isEmpty());
        QVERIFY2(error.contains("UTF-8"), qPrintable(error));
        QVERIFY(config::load(dir.filePath("cut.toml"), QString()).readFailed);
    }

    // An upgrade moves the user's settings from settings.ini into config.toml once, never
    // losing one; the app's own state stays behind.
    void configMovesSettingsFromAnOldSettingsIni() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        const QString ini = dir.filePath("data/settings.ini"), path = dir.filePath("config/chitra/config.toml");
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        // Written the way the last release wrote it.
        {
            QFile f(ini);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[albums]\nsort_order=title\n\n"
                    "[cache]\nlimit_gb=20\nprepare_previews=false\nthumbnails_kept_since_day=20000\n\n"
                    "[icloud]\nsync_paused=true\nwrites=false\n\n"
                    "[map]\ntiles_enabled=false\n\n" // no longer a setting: left alone
                    "[ui]\ninfo_panel_open=true\n");
        }
        config::Values v = config::load(path, ini);
        QVERIFY2(v.warnings.isEmpty(), qPrintable(v.warnings.join('\n')));
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 20.0);
        QCOMPARE(v.value("cache.prepare_previews"), QVariant(false));
        QCOMPARE(v.value("icloud.writes"), QVariant(false));
        QCOMPARE(v.log.size(), 1);
        const QString moved = config::readText(path);
        QCOMPARE(moved, QString("[cache]\nlimit_gb = 20\nprepare_previews = false\n\n[icloud]\nwrites = false\n"));
        {
            QSettings s(ini, QSettings::IniFormat);
            for (const char *gone : {"cache/limit_gb", "cache/prepare_previews", "icloud/writes"})
                QVERIFY2(!s.contains(gone), gone);
            QCOMPARE(s.value("albums/sort_order").toString(), QString("title"));
            QCOMPARE(s.value("cache/thumbnails_kept_since_day").toInt(), 20000);
            QCOMPARE(s.value("icloud/sync_paused").toBool(), true);
            QCOMPARE(s.value("ui/info_panel_open").toBool(), true);
        }
        // Once only: the next start reads config.toml and changes nothing.
        v = config::load(path, ini);
        QVERIFY(v.log.isEmpty() && v.warnings.isEmpty());
        QCOMPARE(config::readText(path), moved);
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 20.0);
    }

    // A config.toml the user already wrote wins and keeps its text; a setting it gets wrong
    // keeps the old value in settings.ini until fixed; a save that fails removes nothing.
    void configMoveNeverLosesASetting() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        const QString ini = dir.filePath("data/settings.ini"), path = dir.filePath("config/chitra/config.toml");
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("config/chitra")));
        {
            QSettings s(ini, QSettings::IniFormat);
            s.setValue("cache/limit_gb", 20);
            s.setValue("icloud/writes", true);
            s.setValue("cache/prepare_previews", false);
        }
        const QString mine = "# mine\n[cache]\nlimit_gb = 50\n[icloud]\nwrites = \"yes\"\n";
        { QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(mine.toUtf8()); }
        config::Values v = config::load(path, ini);
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 50.0); // the file wins
        QCOMPARE(v.value("icloud.writes"), QVariant(false)); // the user's line decides: off, with a warning
        QCOMPARE(v.warnings.size(), 1);
        QCOMPARE(v.value("cache.prepare_previews"), QVariant(false)); // moved
        QCOMPARE(config::readText(path), QString(mine).replace("limit_gb = 50\n", "limit_gb = 50\nprepare_previews = false\n"));
        {
            QSettings s(ini, QSettings::IniFormat);
            QVERIFY(!s.contains("cache/limit_gb"));
            QVERIFY(!s.contains("cache/prepare_previews"));
            QVERIFY(!s.contains("icloud/writes")); // superseded by the line the user wrote
        }

        // A file with a syntax error takes no move: it stays as it is and settings.ini keeps
        // the key, but neither decides until the file can be read (see cacheLimitWaits...).
        QTemporaryDir open;
        const QString ini4 = open.filePath("settings.ini"), path4 = open.filePath("config.toml");
        { QSettings s(ini4, QSettings::IniFormat); s.setValue("cache/limit_gb", 20); }
        { QFile f(path4); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("[map]\nnotes = \"\"\"\nunfinished\n"); }
        v = config::load(path4, ini4);
        QVERIFY(v.value("cache.limit_gb").isNull());
        QVERIFY(v.readFailed);
        QCOMPARE(v.warnings.size(), 1);
        QVERIFY2(v.warnings.first().contains("can't read the file"), qPrintable(v.warnings.join('\n')));
        QCOMPARE(config::readText(path4), QString("[map]\nnotes = \"\"\"\nunfinished\n"));
        QCOMPARE(QSettings(ini4, QSettings::IniFormat).value("cache/limit_gb").toInt(), 20);

        // A value already named like the table (an inline table) can't take a [cache] after
        // it: the move isn't made and settings.ini keeps the key.
        QTemporaryDir inlineDir;
        const QString ini5 = inlineDir.filePath("settings.ini"), path5 = inlineDir.filePath("config.toml");
        { QSettings s(ini5, QSettings::IniFormat); s.setValue("cache/limit_gb", 20); }
        QVERIFY(write(path5, "cache = { prepare_previews = false }\n"));
        QCOMPARE(config::withValue("cache = { prepare_previews = false }\n", "cache.limit_gb", 2.0),
                 QString("cache = { prepare_previews = false }\n"));
        v = config::load(path5, ini5);
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 20.0);
        QCOMPARE(config::readText(path5), QString("cache = { prepare_previews = false }\n"));
        QCOMPARE(QSettings(ini5, QSettings::IniFormat).value("cache/limit_gb").toInt(), 20);

        // A save from the app supersedes the old key a move couldn't finish with, even a
        // reset to the default that leaves config.toml as it was.
        QTemporaryDir resetDir;
        const QString ini6 = resetDir.filePath("settings.ini"), path6 = resetDir.filePath("config.toml");
        { QSettings s(ini6, QSettings::IniFormat); s.setValue("cache/limit_gb", 20); s.setValue("ui/heatmap_pinned", true); }
        QVERIFY(write(path6, "# mine\n"));
        config::Writer writer(path6, ini6);
        writer.set("cache.limit_gb", QVariant()); // Auto
        QVERIFY(writer.flush());
        QVERIFY(!QSettings(ini6, QSettings::IniFormat).contains("cache/limit_gb"));
        QVERIFY(QSettings(ini6, QSettings::IniFormat).contains("ui/heatmap_pinned"));
        QVERIFY(writer.reload().value("cache.limit_gb").isNull());
        QCOMPARE(config::readText(path6), QString("# mine\n"));

        // When settings.ini can't be changed, the old key would bring its value back at the
        // next start: the move says so, and a save from the app fails and is kept to retry.
        QTemporaryDir lockedDir;
        const QString data7 = lockedDir.filePath("data"), ini7 = data7 + "/settings.ini";
        const QString path7 = lockedDir.filePath("config.toml");
        QVERIFY(QDir().mkpath(data7));
        { QSettings s(ini7, QSettings::IniFormat); s.setValue("cache/limit_gb", 20); }
        QVERIFY(QFile::setPermissions(data7, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto unlock = qScopeGuard([&] {
            QFile::setPermissions(data7, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        v = config::load(path7, ini7);
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 20.0);
        QVERIFY2(v.warnings.join('\n').contains("Couldn't remove the settings moved"), qPrintable(v.warnings.join('\n')));
        QVERIFY(v.log.isEmpty());
        QCOMPARE(config::readText(path7), QString("[cache]\nlimit_gb = 20\n"));
        config::Writer lockedWriter(path7, ini7);
        lockedWriter.set("cache.limit_gb", QVariant()); // Auto
        QString iniError;
        QVERIFY(!lockedWriter.flush(&iniError));
        QVERIFY2(iniError.contains("settings.ini"), qPrintable(iniError));
        QVERIFY(readFile(ini7).contains("limit_gb=20")); // on disk: QSettings caches its own removal
        QVERIFY(QFile::setPermissions(data7, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(lockedWriter.flush()); // the kept change goes through now
        QVERIFY(!readFile(ini7).contains("limit_gb"));
        QVERIFY(lockedWriter.reload().value("cache.limit_gb").isNull());

        // The user's choice written with a quoted key is still the user's choice.
        QTemporaryDir quoted;
        const QString ini3 = quoted.filePath("settings.ini"), path3 = quoted.filePath("config.toml");
        { QSettings s(ini3, QSettings::IniFormat); s.setValue("icloud/writes", true); }
        { QFile f(path3); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("[icloud]\n\"\\u0077rites\" = false\n"); }
        v = config::load(path3, ini3);
        QCOMPARE(v.value("icloud.writes"), QVariant(false));
        QCOMPARE(config::readText(path3), QString("[icloud]\n\"\\u0077rites\" = false\n"));
        QVERIFY(!QSettings(ini3, QSettings::IniFormat).contains("icloud/writes"));

        // config.toml can't be saved (its directory is read-only): settings.ini keeps the
        // value, and it still applies for this run.
        QTemporaryDir second;
        const QString ini2 = second.filePath("settings.ini"), locked = second.filePath("locked");
        QVERIFY(QDir().mkpath(locked));
        { QSettings s(ini2, QSettings::IniFormat); s.setValue("cache/limit_gb", 7); }
        QVERIFY(QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        v = config::load(locked + "/config.toml", ini2);
        QVERIFY(QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 7.0);
        QCOMPARE(v.warnings.size(), 1);
        QVERIFY2(v.warnings.first().contains("settings.ini keeps"), qPrintable(v.warnings.first()));
        QVERIFY(!QFileInfo::exists(locked + "/config.toml"));
        QCOMPARE(QSettings(ini2, QSettings::IniFormat).value("cache/limit_gb").toInt(), 7);

        // config.toml exists but can't be read: it's left alone and settings.ini keeps its
        // keys, but they don't apply meanwhile: the file may have changed them since, and an
        // old writes = true must not switch iCloud writes back on. Writes fail closed. (The
        // backend then evicts only for low disk: cacheLimitWaitsForAnUnreadableConfig.)
        { QSettings s(ini2, QSettings::IniFormat); s.setValue("icloud/writes", true); }
        const QString unreadable = second.filePath("unreadable.toml");
        { QFile f(unreadable); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("[cache]\nlimit_gb = 9\n"); }
        QVERIFY(QFile::setPermissions(unreadable, QFileDevice::WriteOwner));
        v = config::load(unreadable, ini2);
        QVERIFY(QFile::setPermissions(unreadable, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        QVERIFY(v.readFailed);
        QVERIFY(v.value("cache.limit_gb").isNull());
        QCOMPARE(v.value("icloud.writes"), QVariant(false));
        QVERIFY(QSettings(ini2, QSettings::IniFormat).value("icloud/writes").toBool());
        QVERIFY2(v.warnings.first().contains("Couldn't read"), qPrintable(v.warnings.join('\n')));
        QCOMPARE(config::readText(unreadable), QString("[cache]\nlimit_gb = 9\n"));
        QCOMPARE(QSettings(ini2, QSettings::IniFormat).value("cache/limit_gb").toInt(), 7);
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
            chitra::ICloudSource source(&db, &cache, dir.filePath("session"), fakeSync);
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
        opts.syncExecutable = fakeSync;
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
            QCOMPARE(sent.first().value("protocol").toInt(), 15);
            QCOMPARE(sent.first().value("icloud_writes"), QJsonValue(true));

            backend.signOut();
            QTRY_COMPARE(backend.authState(), QString("needs_login"));
            QTRY_COMPARE(capsOf(backend), QStringList());

            // Signed in again, then the sidecar dies while writes are on: the UI can't
            // offer a write nobody can perform.
            backend.retryAuth();
            QTRY_COMPARE(backend.authState(), QString("offline"));
            QCOMPARE(capsOf(backend), QStringList());
        }

        // With the switch off the hello says so.
        QVERIFY(QFile::remove(fakeSync + ".commands"));
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = false\n"));
        {
            chitra::Backend backend(opts, &picker);
            QTRY_COMPARE(backend.authState(), QString("authenticated"));
            const QList<QJsonObject> sent = readCommands(fakeSync + ".commands");
            QVERIFY(!sent.isEmpty());
            QCOMPARE(sent.first().value("protocol").toInt(), 15);
            QCOMPARE(sent.first().value("icloud_writes"), QJsonValue(false));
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
        opts.syncExecutable = fakeSync;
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
        QVERIFY2(backend.errorMessage().contains("chitra-sync"), qPrintable(backend.errorMessage()));
        QCOMPARE(backend.noticeMessage(), QString());
    }

    // #410: Sign Out and Remove empties the folders in the sidecar, while a copied video or a
    // pasted image may still be on its way into one. Those delete themselves.
    // Keeping the library deletes nothing.
    void removingTheLibraryTakesWhatIsStillBeingSaved_data() {
        QTest::addColumn<bool>("removeLibrary");
        QTest::addColumn<bool>("copyAfterwards");
        QTest::newRow("remove") << true << false;
        QTest::newRow("remove, copied before it began") << true << true;
        QTest::newRow("keep") << false << false;
    }

    void removingTheLibraryTakesWhatIsStillBeingSaved() {
        QFETCH(bool, removeLibrary);
        QFETCH(bool, copyAfterwards);
        QTemporaryDir dir;
        chitra::Backend::Options opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(QDir().mkpath(dir.filePath("cache/video")));
        QVERIFY(write(dir.filePath("cache/video/clip.mov"), "video"));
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
            QVERIFY(db.recordCacheEntry("icloud|clip", chitra::CacheTier::Video, "video/clip.mov", 5, 1));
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
        opts.syncExecutable = fakeSync;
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
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied video to clipboard"));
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
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        QVERIFY(backend.viewerMediaLoading());

        backend.signOut();
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaError().contains("Sync stopped"));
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
        opts.syncExecutable = fakeSync;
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
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/deletions_sidecar.py"), sidecar));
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
        opts.syncExecutable = sidecar;
        FakeFilePicker picker;
        {
            chitra::Backend backend(opts, &picker);
            QTRY_COMPARE(backend.heldDeletions(), 5);
            QCOMPARE(backend.totalCount(), 30);
            QCOMPARE(commands("hello").constFirst().value("protocol").toInt(), 15);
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
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/deletions_sidecar.py"), sidecar));
        QVERIFY(QFile::setPermissions(sidecar, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.autoStartICloud = true;
        opts.syncExecutable = sidecar;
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
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;

        // Not paused: signing in starts an incremental sync, as before.
        {
            chitra::Backend backend(opts, &picker);
            QVERIFY(!backend.syncPaused());
            QTRY_COMPARE(commands("sync_start").size(), 1);
            QCOMPARE(commands("sync_start").first().value("mode").toString(), QString("incremental"));

            QSignalSpy changed(&backend, &chitra::Backend::syncChanged);
            backend.toggleSyncPaused();
            QVERIFY(backend.syncPaused());
            QCOMPARE(changed.count(), 1);
            QTRY_COMPARE(commands("sync_stop").size(), 1);
            QCOMPARE(QSettings(settingsPath, QSettings::IniFormat).value("icloud/sync_paused").toBool(), true);
        }

        // Paused across a restart: nothing asks the sidecar for a catalog sync.
        QVERIFY(QFile::remove(logPath));
        {
            chitra::Backend backend(opts, &picker);
            QVERIFY(backend.syncPaused());
            expectNoSyncAfterFocusAndRefresh(backend);
            QCOMPARE(commands("sync_stop").size(), 0); // nothing was running to stop

            // Resuming asks for an incremental sync, which continues an interrupted crawl.
            backend.setSyncPaused(false);
            QVERIFY(!backend.syncPaused());
            QTRY_COMPARE(commands("sync_start").size(), 1);
            QCOMPARE(commands("sync_start").first().value("mode").toString(), QString("incremental"));
            QCOMPARE(QSettings(settingsPath, QSettings::IniFormat).value("icloud/sync_paused").toBool(), false);
        }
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
        opts.syncExecutable = fakeSync;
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

    // F0.8c / Q14: with a cap, the newest thumbnails stay and the oldest go first; the
    // newest year always stays; only Tier 1 files under thumbs/ are ever removed, and
    // no catalog row changes.
    void thumbnailCapEvictsOldestFirstAndKeepsTheNewestYear() {
        QTemporaryDir dir;
        const QString dataDir = dir.filePath("data"), cacheDir = dir.filePath("cache");
        const auto paths = seedCapLibrary(dataDir, cacheDir);
        QCOMPARE(paths.size(), 24);
        const QString dbPath = QDir(dataDir).filePath("catalog.db");
        const QStringList catalogBefore{QString::number(catalogRows(dbPath, "assets")),
                                        QString::number(catalogRows(dbPath, "masters")),
                                        QString::number(catalogRows(dbPath, "sources"))};

        const auto usage = chitra::ThumbnailCap::measure(dbPath);
        QVERIFY(usage.ok);
        QCOMPARE(usage.thumbFiles, 22);
        QCOMPARE(usage.thumbBytes, qint64(22000));
        QCOMPARE(usage.originalsBytes, qint64(10000));

        // Fits: nothing is scanned or removed.
        auto fits = chitra::ThumbnailCap::enforce(dbPath, cacheDir, 22000);
        QVERIFY(!fits.ran);
        QCOMPARE(fits.evicted, 0);

        // 12000 B cap -> down to 10800 B newest-first: 2026 and 2025 fit (10000 B), 2024, 2023
        // and the orphan go. The "evil" row is over the line too, but points outside thumbs/.
        auto capped = chitra::ThumbnailCap::enforce(dbPath, cacheDir, 12000);
        QVERIFY2(capped.error.isEmpty(), qPrintable(capped.error));
        QVERIFY(capped.ran);
        QCOMPARE(capped.evicted, 11);
        QCOMPARE(capped.evictedBytes, qint64(11000));
        QCOMPARE(capped.keptSinceDay, 20250301);
        for (int year : {2026, 2025})
            for (int d = 1; d <= 5; ++d)
                QVERIFY2(QFileInfo::exists(paths.value(QString("a%1-%2").arg(year).arg(d))), qPrintable(QString::number(year)));
        for (int year : {2024, 2023})
            for (int d = 1; d <= 5; ++d)
                QVERIFY2(!QFileInfo::exists(paths.value(QString("a%1-%2").arg(year).arg(d))), qPrintable(QString::number(year)));
        QVERIFY(!QFileInfo::exists(paths.value("orphan")));
        QVERIFY(QFileInfo::exists(paths.value("display")));
        QVERIFY(QFileInfo::exists(paths.value("original")));
        auto after = chitra::ThumbnailCap::measure(dbPath);
        QCOMPARE(after.thumbFiles, 11); // 10 kept + the evil row, left alone
        QCOMPARE(after.originalsBytes, qint64(10000));
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, cacheDir);
            QVERIFY(cache.lookupPath("t-a2023-1", chitra::CacheTier::Thumb, false).isEmpty());
            QVERIFY(!cache.lookupPath("t-a2025-1", chitra::CacheTier::Thumb, false).isEmpty());
            QVERIFY(!cache.lookupPath("icloud|a2023-1", chitra::CacheTier::Display, false).isEmpty());
            QVERIFY(!cache.lookupPath("o-a2023-1", chitra::CacheTier::Original, false).isEmpty());
            QVERIFY(db.hasCacheEntry("t-evil", chitra::CacheTier::Thumb));
        }

        // A cap smaller than the newest year still keeps all of it.
        auto tiny = chitra::ThumbnailCap::enforce(dbPath, cacheDir, 2000);
        QVERIFY(tiny.ran);
        QCOMPARE(tiny.evicted, 5);
        QCOMPARE(tiny.keptSinceDay, 20260301);
        for (int d = 1; d <= 5; ++d) {
            QVERIFY(QFileInfo::exists(paths.value(QString("a2026-%1").arg(d))));
            QVERIFY(!QFileInfo::exists(paths.value(QString("a2025-%1").arg(d))));
        }
        QVERIFY(QFileInfo::exists(paths.value("original")));
        QCOMPARE((QStringList{QString::number(catalogRows(dbPath, "assets")),
                              QString::number(catalogRows(dbPath, "masters")),
                              QString::number(catalogRows(dbPath, "sources"))}),
                 catalogBefore);
    }

    void thumbnailCapPreservesRecognizablePreview() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache");
        const auto paths = seedCapLibrary(data, root);
        QVERIFY(writeTestImage(paths.value("a2023-1"), Qt::red, 640, 480));
        const auto result = chitra::ThumbnailCap::enforce(QDir(data).filePath("catalog.db"), root, 12000);
        QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
        QVERIFY(!QFileInfo::exists(paths.value("a2023-1")));
        chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, root);
        const QImage preview(cache.lookupPath("t-a2023-1", chitra::CacheTier::Preview, false));
        QVERIFY(!preview.isNull());
        QCOMPARE(preview.size(), QSize(192, 144));
        QVERIFY(preview.pixelColor(80, 60).red() > 240);
        QVERIFY(QFileInfo::exists(paths.value("original")));
    }

    void previewPreparationBackfillsInBoundedBatchesAndRecovers() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache");
        const auto paths = seedCapLibrary(data, root);
        QVERIFY(writeTestImage(paths.value("a2026-1"), Qt::green, 800, 600));
        const QString dbPath = QDir(data).filePath("catalog.db");
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(requests.size(), 1);
        const QStringList first = requests[0][1].toStringList();
        QCOMPARE(first.size(), 16);
        QVERIFY(!first.contains("a2026-1")); // reused the cached pixels
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, root);
        QVERIFY(!cache.lookupPath("t-a2026-1", chitra::CacheTier::Preview, false).isEmpty());
        prep.setEnabled(false);
        const QString photo = dir.filePath("download.png");
        QVERIFY(writeTestImage(photo, Qt::red, 640, 480));
        for (int i = 0; i < first.size(); ++i) {
            if (i == 0)
                prep.assetFailed("icloud", first[i], chitra::CacheTier::PreviewSource);
            else if (i == 1)
                prep.cancelled({first[i]});
            else
                prep.assetReady("icloud", first[i], chitra::CacheTier::PreviewSource,
                    cache.storeBytes("t-" + first[i], chitra::CacheTier::PreviewSource, "jpg", readFile(photo)));
        }
        QTRY_VERIFY(!cache.lookupPath("t-" + first.last(), chitra::CacheTier::Preview, false).isEmpty());
        QCOMPARE(requests.size(), 1); // suspended: no subsequent batch
        prep.setEnabled(true);
        QTRY_COMPARE(requests.size(), 2);
        const QStringList second = requests[1][1].toStringList();
        QVERIFY(second.size() <= 16);
        QVERIFY(!second.contains(first[0])); // no automatic retries within a pass
        QVERIFY(!second.contains(first[1]));
        for (const QString &id : second)
            prep.assetReady("icloud", id, chitra::CacheTier::PreviewSource,
                cache.storeBytes("t-" + id, chitra::CacheTier::PreviewSource, "jpg", readFile(photo)));
        QTRY_COMPARE(finished.size(), 1);
        prep.refresh();
        QTRY_COMPARE(requests.size(), 3);
        const QStringList retry = requests[2][1].toStringList();
        QVERIFY(retry.contains(first[0]));
        QVERIFY(retry.contains(first[1]));
        for (const QString &id : retry)
            prep.assetFailed("icloud", id, chitra::CacheTier::PreviewSource);
        QTRY_COMPARE(finished.size(), 2);
    }

    void previewPreparationReusesInterruptedCopiesAndFiltersSources() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache");
        const auto paths = seedCapLibrary(data, root);
        for (auto it = paths.cbegin(); it != paths.cend(); ++it)
            if (it.key().startsWith("a20"))
                QVERIFY(writeTestImage(it.value(), Qt::blue, 400, 300));
        const QString dbPath = QDir(data).filePath("catalog.db");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, root);
        {
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            chitra::LightAsset asset;
            asset.sourceId = "icloud_shared";
            asset.assetId = "shared-photo";
            asset.thumbChecksum = "t-" + asset.assetId;
            asset.filename = "fixture.jpg";
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {asset}));
            QVERIFY(!cache.storeBytes(asset.thumbChecksum, chitra::CacheTier::PreviewSource,
                                     "jpg", readFile(paths.value("a2026-1"))).isEmpty());
        }
        sqlite3 *writer = nullptr;
        QVERIFY(sqlite3_open(QFile::encodeName(dbPath).constData(), &writer) == SQLITE_OK);
        QCOMPARE(sqlite3_exec(writer, "UPDATE assets SET is_deleted=1 WHERE asset_id='a2023-5';", nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close(writer);
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy ready(&prep, &chitra::PreviewPreparation::previewReady);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(requests.size(), 0);
        QCOMPARE(ready.size(), 20); // nineteen active library photos plus the shared photo
        QVERIFY(!cache.lookupPath("t-shared-photo", chitra::CacheTier::Preview, false).isEmpty());
        QVERIFY(cache.lookupPath("t-shared-photo", chitra::CacheTier::PreviewSource, false).isEmpty());
        QVERIFY(cache.lookupPath("t-a2023-5", chitra::CacheTier::Preview, false).isEmpty());
    }

    void previewPreparationDoesNotPoisonAnOldSharedFingerprint() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db"), root = dir.filePath("cache");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::SourceInfo info;
        info.sourceId = "icloud";
        info.kind = "icloud";
        QVERIFY(db.upsertSource(info));
        chitra::LightAsset photo, other;
        photo.sourceId = other.sourceId = "icloud";
        photo.assetId = "photo";
        other.assetId = "other";
        photo.thumbChecksum = other.thumbChecksum = "old-fingerprint";
        QVERIFY(fixtures::seedAssets(db, "icloud", {photo, other}));
        chitra::CacheManager cache(&db, root);
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(requests.size(), 1);
        photo.thumbChecksum = "new-fingerprint"; // edit while the request is pending
        QVERIFY(fixtures::seedAssets(db, "icloud", {photo, other}));
        const QString red = dir.filePath("red.png");
        QVERIFY(writeTestImage(red, Qt::red, 640, 480));
        const QString source = cache.storeBytes("new-fingerprint", chitra::CacheTier::PreviewSource, "jpg", readFile(red));
        prep.assetReady("icloud", "photo", chitra::CacheTier::PreviewSource, source);
        prep.assetFailed("icloud", "other", chitra::CacheTier::PreviewSource);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(cache.lookupPath("old-fingerprint", chitra::CacheTier::Preview, false).isEmpty());
        prep.refresh();
        QTRY_COMPARE(requests.size(), 2);
        QVERIFY(!requests[1][1].toStringList().contains("photo")); // reuse the correctly keyed working copy
        prep.assetFailed("icloud", "other", chitra::CacheTier::PreviewSource);
        QTRY_COMPARE(finished.size(), 2);
        const QImage preview(cache.lookupPath("new-fingerprint", chitra::CacheTier::Preview, false));
        QVERIFY(!preview.isNull());
        QVERIFY(preview.pixelColor(80, 60).red() > 240);
    }

    void previewPreparationStopsAtWriteFailureInsteadOfFillingTheDisk() {
        QTemporaryDir dir;
        const QString data = dir.filePath("data"), root = dir.filePath("cache");
        seedCapLibrary(data, root);
        chitra::PreviewPreparation prep(QDir(data).filePath("catalog.db"), root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy errors(&prep, &chitra::PreviewPreparation::error);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(requests.size(), 1);
        const QStringList first = requests[0][1].toStringList();
        QCOMPARE(first.size(), 16);
        const QString image = dir.filePath("download.png");
        QVERIFY(writeTestImage(image, Qt::red, 640, 480));
        QVERIFY(write(QDir(root).filePath("previews"), "blocks writes"));
        chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, root);
        prep.assetReady("icloud", first[0], chitra::CacheTier::PreviewSource,
            cache.storeBytes("t-" + first[0], chitra::CacheTier::PreviewSource, "jpg", readFile(image)));
        QTRY_COMPARE(errors.size(), 1);
        for (int i = 1; i < first.size(); ++i)
            prep.assetFailed("icloud", first[i], chitra::CacheTier::PreviewSource);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(requests.size(), 1); // no request for the remaining library
    }

    void previewPreparationKeepsWorkingCopyAfterWriteFailureAndRecovers() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db"), root = dir.filePath("cache");
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::SourceInfo info;
        info.sourceId = "icloud";
        info.kind = "icloud";
        QVERIFY(db.upsertSource(info));
        chitra::LightAsset asset;
        asset.sourceId = "icloud";
        asset.assetId = "photo";
        asset.thumbChecksum = "thumb-photo";
        QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
        chitra::CacheManager cache(&db, root);
        const QString image = dir.filePath("image.png");
        QVERIFY(writeTestImage(image, Qt::red, 400, 300));
        const QString source = cache.storeBytes("thumb-photo", chitra::CacheTier::PreviewSource, "jpg", readFile(image));
        QVERIFY(!source.isEmpty());
        // Start with no cached source, then deliver it as an actual download.
        const QByteArray bytes = readFile(source);
        QVERIFY(cache.discardPreviewSource("thumb-photo"));
        chitra::PreviewPreparation prep(dbPath, root);
        QSignalSpy requests(&prep, &chitra::PreviewPreparation::thumbnailsNeeded);
        QSignalSpy errors(&prep, &chitra::PreviewPreparation::error);
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        prep.setEnabled(true);
        QTRY_COMPARE(requests.size(), 1);
        QCOMPARE(cache.storeBytes("thumb-photo", chitra::CacheTier::PreviewSource, "jpg", bytes), source);
        QVERIFY(write(QDir(root).filePath("previews"), "blocks directory creation"));
        prep.assetReady("icloud", "photo", chitra::CacheTier::PreviewSource, source);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(errors.size(), 1);
        QVERIFY(QFileInfo::exists(source));
        QVERIFY(cache.lookupPath("thumb-photo", chitra::CacheTier::Preview, false).isEmpty());
        QVERIFY(QFile::remove(QDir(root).filePath("previews")));
        prep.refresh();
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(requests.size(), 1); // recovery used the retained working pixels
        QVERIFY(!QFileInfo::exists(source));
        QVERIFY(!cache.lookupPath("thumb-photo", chitra::CacheTier::Preview, false).isEmpty());
    }

    void cacheLimitSettingIsAutoByDefault() {
        using chitra::cachelimit::fixedBytes;
        for (const QVariant &off : {QVariant(), QVariant(0.0), QVariant(-1.0), QVariant("abc"), QVariant("")})
            QVERIFY2(!fixedBytes(off).has_value(), qPrintable(off.toString()));
        QCOMPARE(fixedBytes(2.5).value_or(0), qint64(2.5 * 1024 * 1024 * 1024));
        QCOMPARE(fixedBytes(5000.0).value_or(0), qint64(chitra::cachelimit::kMaxFixedGb) * chitra::cachelimit::kGiB);
    }


    // The limit: Auto is 10% of the disk, a fixed limit replaces that ceiling, and
    // either is lowered (never below 2 GB) when other files leave less than 10% of
    // the disk free. Thumbnails get up to 75%, Tier 2 the rest.
    void cacheLimitAccountsForRetainedPreviews() {
        using namespace chitra::cachelimit;
        const qint64 G = kGiB;
        const auto limit = compute(10 * G, 500 * G, 400 * G, 6 * G, 2 * G, G);
        QCOMPARE(limit.limitBytes, 10 * G);
        QCOMPARE(limit.thumbCapBytes, qint64(6.5 * G));
        QCOMPARE(limit.tier2BudgetBytes, 3 * G);
        const auto lowDisk = compute(std::nullopt, 500 * G, 38 * G, 15 * G, 5 * G, 2 * G);
        QCOMPARE(lowDisk.limitBytes, 10 * G); // every cached byte counts as occupied room
        QVERIFY(lowDisk.lowDisk);
        const auto full = compute(10 * G, 500 * G, 400 * G, 6 * G, 2 * G, 12 * G);
        QCOMPARE(full.thumbCapBytes, 0);
        QCOMPARE(full.tier2BudgetBytes, 0);
    }

    void cacheLimitFollowsTheDiskAndItsFreeSpace() {
        using namespace chitra::cachelimit;
        const qint64 G = kGiB;
        const auto close = [](qint64 a, qint64 b) { return qAbs(a - b) <= 1; };

        // A roomy 500 GB disk: Auto is 50 GB, whatever the cache holds.
        auto l = compute(std::nullopt, 500 * G, 400 * G, 6 * G, 3 * G);
        QVERIFY(close(l.limitBytes, 50 * G));
        QVERIFY(!l.lowDisk);
        QVERIFY(close(l.thumbCapBytes, qint64(37.5 * G)));
        QVERIFY(close(l.tier2BudgetBytes, 44 * G)); // the room thumbnails don't use
        // Growing the cache takes the same bytes from free space: the limit stays put.
        QCOMPARE(compute(std::nullopt, 500 * G, 380 * G, 26 * G, 3 * G).limitBytes, l.limitBytes);

        // A small 32 GB disk: 10% of it.
        QVERIFY(close(compute(std::nullopt, 32 * G, 20 * G, 0, 0).limitBytes, qint64(3.2 * G)));
        // A tiny one: never below the 2 GB floor.
        QCOMPARE(compute(std::nullopt, 8 * G, 6 * G, 0, 0).limitBytes, kFloorBytes);
        // Before it was measured, never more than it turns out to be.
        QCOMPARE(least(std::nullopt).limitBytes, kFloorBytes);
        QCOMPARE(least(50 * G).limitBytes, kFloorBytes);
        QCOMPARE(least(G / 2).limitBytes, G / 2);

        // Other files fill the 500 GB disk: 20 GB cached + 40 GB free - 50 GB reserve.
        l = compute(std::nullopt, 500 * G, 40 * G, 15 * G, 5 * G);
        QVERIFY(l.lowDisk);
        QVERIFY(close(l.limitBytes, 10 * G));
        // Thumbnails over their share leave Tier 2 a quarter of the limit.
        QVERIFY(close(l.tier2BudgetBytes, qint64(2.5 * G)));
        // Completely full: the floor.
        l = compute(std::nullopt, 500 * G, 0, 1 * G, 0);
        QVERIFY(l.lowDisk);
        QCOMPARE(l.limitBytes, kFloorBytes);

        // A fixed limit replaces the ceiling, and the low-disk guard still applies.
        l = compute(8 * G, 500 * G, 400 * G, 0, 0);
        QCOMPARE(l.limitBytes, 8 * G);
        QVERIFY(!l.lowDisk);
        l = compute(100 * G, 500 * G, 40 * G, 15 * G, 5 * G);
        QVERIFY(l.lowDisk);
        QVERIFY(close(l.limitBytes, 10 * G));
        // A fixed limit below the floor is kept as set.
        QCOMPARE(compute(G, 500 * G, 0, 0, 0).limitBytes, G);

        // Free space unknown (or CHITRA_CACHE_DISK_GUARD=0): Auto still follows the disk
        // size, and nothing lowers either limit.
        l = compute(std::nullopt, 500 * G, -1, 15 * G, 5 * G);
        QVERIFY(close(l.limitBytes, 50 * G));
        QVERIFY(!l.lowDisk);
        QCOMPARE(compute(100 * G, 500 * G, -1, 15 * G, 5 * G).limitBytes, 100 * G);

        // Disk size unknown: Auto falls back to 10 GB; a fixed limit is used as is.
        QCOMPARE(compute(std::nullopt, 0, -1, 0, 0).limitBytes, kUnknownDiskBytes);
        QCOMPARE(compute(30 * G, 0, -1, 0, 0).limitBytes, 30 * G);
    }

    // Auto on a test disk keeps every file of this tiny cache; a fixed limit is applied
    // off the GUI thread at startup: the oldest thumbnails go first (the newest year
    // stays), Tier 2 gets what thumbnails leave, and Diagnostics reports what it kept.
    void backendAppliesTheCacheLimit() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const auto paths = seedCapLibrary(opts.dataDir, opts.cacheDir);
        QCOMPARE(paths.size(), 24);
        {
            chitra::Backend backend(opts, new FakeFilePicker);
            QCOMPARE(backend.cacheLimitGb(), 0);
            QTRY_COMPARE(backend.thumbnailFiles(), 22);
            QVERIFY(backend.cacheLimitInForceGb() >= 2.0);
            QCOMPARE(backend.cacheThumbMb(), 22000.0 / (1024 * 1024));
            QCOMPARE(backend.cacheOriginalsMb(), 10000.0 / (1024 * 1024));
            QCOMPARE(backend.thumbnailProjectedMb(), 22000.0 / (1024 * 1024)); // 20 photos, 22 files
            QVERIFY(!backend.thumbnailsKeptSince().isValid());
        }
        for (const QString &path : paths)
            QVERIFY2(QFileInfo::exists(path), qPrintable(path));

        // 16,000 bytes: thumbnails may keep 12,000, Tier 2 gets the other 4,000.
        QVERIFY(writeConfig(opts, "[cache]\nlimit_gb = " + QByteArray::number(16000.0 / (1024.0 * 1024 * 1024), 'g', 17) + "\n"));
        chitra::Backend backend(opts, new FakeFilePicker);
        QCOMPARE(backend.cacheLimitGb(), 1); // shown as the smallest whole GB
        QTRY_VERIFY(!QFileInfo::exists(paths.value("a2023-5")));
        QTRY_COMPARE(backend.thumbnailFiles(), 11);
        QCOMPARE(backend.thumbnailsKeptSince(), QDate(2025, 3, 1));
        QVERIFY(QFileInfo::exists(paths.value("a2026-1")));
        QTRY_VERIFY(!QFileInfo::exists(paths.value("display")));
        QVERIFY(!QFileInfo::exists(paths.value("original")));
        QTRY_COMPARE(backend.cacheOriginalsMb(), 0.0);
        QCOMPARE(backend.totalCount(), 20);
    }

    // Turning Auto off fixes the limit at the one in force; the setter saves it and Auto
    // removes it again.
    void cacheLimitRunsDuringContinuousAssetArrivals() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const auto paths = seedCapLibrary(opts.dataDir, opts.cacheDir);
        QVERIFY(!paths.isEmpty());
        const QString mock = dir.filePath("continuous-arrivals");
        const QString rel = QDir(opts.cacheDir).relativeFilePath(paths.value("a2026-1"));
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\nimport json, sys, threading\n"
            "stop=threading.Event()\n"
            "def send():\n"
            "    while not stop.wait(0.1):\n"
            "        print(json.dumps({'event':'asset_ready','source_id':'icloud','asset_id':'a2026-1',"
            "'tier':'thumb','cache_key':'t-a2026-1','rel_path':") + QJsonDocument(QJsonArray{rel}).toJson(QJsonDocument::Compact).trimmed().mid(1).chopped(1) + QByteArray(
            "}),flush=True)\n"
            "for line in sys.stdin:\n"
            "    msg=json.loads(line)\n"
            "    if msg.get('cmd')=='auth_resume': threading.Thread(target=send,daemon=True).start()\n"
            "    elif msg.get('cmd')=='shutdown': stop.set(); break\n");
        QVERIFY(write(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.syncExecutable = mock;
        opts.autoStartICloud = true;
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.cacheThumbMb(), 22000.0 / (1024 * 1024));
        chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, opts.cacheDir);
        QVERIFY(!cache.storeBytes("additional", chitra::CacheTier::Thumb, "jpg", QByteArray(1024 * 1024, 'x')).isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(backend.cacheThumbMb(), (22000.0 + 1024 * 1024) / (1024 * 1024), 15000);
    }

    // A config.toml that can't be read at startup hides the user's cache limit; Auto could
    // be far below it, so until the file can be read only the low-disk guard evicts (the
    // largest limit there can be), and the disk still can't fill up.
    void cacheLimitWaitsForAnUnreadableConfig() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QHash<QString, QString> seeded = seedCapLibrary(opts.dataDir, opts.cacheDir);
        writeConfig(opts, "[cache]\nlimit_gb = 1\n");
        QVERIFY(QFile::setPermissions(opts.configPath, QFileDevice::WriteOwner));
        chitra::Backend backend(opts, new FakeFilePicker);
        // The pass runs, under the largest limit or the disk's own guard (at least the 2 GB floor).
        QTRY_VERIFY(backend.cacheLimitInForceGb() >= 2.0);
        QCOMPARE(backend.cacheLimitGb(), 0);
        for (const QString &path : seeded)
            QVERIFY2(QFileInfo::exists(path), qPrintable(path));
        QVERIFY(QFile::setPermissions(opts.configPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        QTRY_COMPARE(backend.cacheLimitInForceGb(), 1.0);
        QCOMPARE(backend.cacheLimitGb(), 1);
    }

    void backendCacheLimitSetterPersists() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        seedCapLibrary(opts.dataDir, opts.cacheDir);
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_VERIFY(backend.cacheLimitInForceGb() > 0);
        QSignalSpy changed(&backend, &chitra::Backend::cacheChanged);
        backend.setCacheLimitGb(1);
        QCOMPARE(backend.cacheLimitGb(), 1);
        QVERIFY(changed.count() >= 1);
        // Below the 2 GB floor, so the low-disk guard can't lower it on any test machine.
        QTRY_COMPARE(backend.cacheLimitInForceGb(), 1.0);
        // Saved to config.toml off the GUI thread; Auto is the default, so it leaves the file.
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("[cache]\nlimit_gb = 1\n"));
        backend.setCacheLimitGb(0);
        QCOMPARE(backend.cacheLimitGb(), 0);
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("[cache]\n"));
    }

    // #64: Qt's image reader thread owns and deletes image responses while decode
    // threads finish and post their results. A response must never be posted to after
    // it was deleted (a QPointer read on the decode thread raced with that and crashed
    // about once per hundred cold starts on CI). The thumbnails here are junk bytes, so
    // every request goes to the decode pool and posts a placeholder back quickly.
    // Under the sanitizer profile a post to a deleted response fails the run.
    void imageResponsesCanBeDeletedWhileDecodesFinish() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QCOMPARE(seedCapLibrary(opts.dataDir, opts.cacheDir).size(), 24);
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), 20);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        std::atomic<int> delivered{0};
        const auto reader = [&](int seed) {
            // One request in flight per reader, deleted 0-20 ms later: across the run
            // some deletions land while a decode thread is posting its result.
            for (int i = 0; i < 250; ++i) {
                const int n = (i * 7 + seed) % 20;
                const QString id = QStringLiteral("thumb/icloud%7Ca%1-%2").arg(2023 + n / 5).arg(n % 5 + 1);
                QQuickImageResponse *resp = provider->requestImageResponse(id, QSize(64, 64));
                QThread::usleep((i * 997 + seed * 211) % 20000);
                if (i % 50 == 0) {
                    // Keep one now and then: results still arrive on the reader thread.
                    QSignalSpy done(resp, &QQuickImageResponse::finished);
                    QDeadlineTimer deadline(5000);
                    while (done.isEmpty() && !deadline.hasExpired())
                        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
                    if (!done.isEmpty() && resp->errorString().isEmpty())
                        delivered.fetch_add(1);
                }
                delete resp;
                QCoreApplication::processEvents();
            }
        };
        std::vector<std::unique_ptr<QThread>> readers;
        for (int t = 0; t < 4; ++t) {
            readers.emplace_back(QThread::create(reader, t));
            readers.back()->start();
        }
        for (auto &t : readers)
            QVERIFY(t->wait(120000));
        QCOMPARE(delivered.load(), 4 * 5);
    }

    // #115: the same race for map tiles. Many responses wait for one tile. Once the first
    // is delivered, the reader thread deletes the others from the far end while the render
    // thread is still posting its way towards them, so the two meet in every round.
    void mapTileResponsesCanBeDeletedWhileTilesFinish() {
        constexpr int kRounds = 200;
        std::atomic<int> delivered{0};
        std::unique_ptr<QThread> reader(QThread::create([&] {
            chitra::MapTileProvider provider;
            for (int i = 0; i < kRounds; ++i) {
                // A new tile each round, as a cached one is posted from this thread. Large
                // ones over land render slowly enough for every request to be waiting.
                const QString id = QStringLiteral("dark/6/%1/%2").arg(32 + i % 16).arg(16 + i / 16);
                std::vector<std::unique_ptr<QQuickImageResponse>> responses;
                for (int n = 0; n < 1000; ++n)
                    responses.emplace_back(provider.requestImageResponse(id, QSize(1024, 1024)));
                bool done = false;
                QObject::connect(responses.front().get(), &QQuickImageResponse::finished, [&] {
                    while (responses.size() > 1) {
                        if (responses.size() % 2) // cancelled first, as Qt does, or just deleted
                            responses.back()->cancel();
                        responses.pop_back();
                    }
                    done = true;
                });
                QDeadlineTimer deadline(5000);
                while (!done && !deadline.hasExpired())
                    QCoreApplication::processEvents();
                std::unique_ptr<QQuickTextureFactory> tile(responses.front()->textureFactory());
                if (done && tile && tile->textureSize() == QSize(1024, 1024))
                    delivered.fetch_add(1);
            }
        }));
        reader->start();
        QVERIFY(reader->wait(120000));
        QCOMPARE(delivered.load(), kRounds);
    }

    // F0.8c: decoded thumbnails are bounded by a byte budget the grid sizes from its
    // viewport, viewer images live apart and go when the viewer closes, and a hidden
    // window drops them all.
    void decodedImageMemoryFollowsTheViewport() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo source;
            source.sourceId = "icloud";
            source.kind = "icloud";
            source.label = "iCloud Photos";
            source.configJson = "{}";
            QVERIFY(db.upsertSource(source));
            const QString png = dir.filePath("photo.png");
            QVERIFY(writeTestImage(png, QColor("#2050d0"), 400, 300));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 40; ++i) {
                chitra::LightAsset a;
                a.sourceId = source.sourceId;
                a.assetId = QString("p%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL - i * 1000;
                a.width = 400;
                a.height = 300;
                files.insert(a.assetId, png);
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, source.sourceId, assets, files));
        }
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), 40);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        using P = chitra::ThumbImageProvider;

        // 60 tiles of 166 px: 60 * 166^2 * 4 bytes * 4/3 (aspect) * 3 viewports.
        backend.setThumbnailViewport(60, 166);
        QCOMPARE(provider->thumbnailBudget(), qint64(26453760));
        backend.setThumbnailViewport(10, 100);
        QCOMPARE(provider->thumbnailBudget(), P::kMinThumbBudgetBytes);
        backend.setThumbnailViewport(400, 1000);
        QCOMPARE(provider->thumbnailBudget(), P::kMaxThumbBudgetBytes);
        backend.setThumbnailViewport(2, 300);
        QCOMPARE(provider->thumbnailBudget(), P::kMinThumbBudgetBytes);

        // 40 thumbnails of 400x300 (480,000 B each, 19.2 MB) against the 8 MiB floor.
        for (int i = 0; i < 40; ++i) {
            auto response = requestImage(provider.get(), QString("thumb/icloud%7Cp%1?r=0").arg(i), QSize(300, 300));
            QVERIFY(response->errorString().isEmpty());
        }
        const qint64 thumbs = provider->thumbnailCacheBytes();
        QVERIFY2(thumbs <= P::kMinThumbBudgetBytes && thumbs > P::kMinThumbBudgetBytes - 480000,
                 qPrintable(QString::number(thumbs)));

        // A new tile size drops what was decoded for the old one, also under a revision that
        // is percent-encoded ("%2B" isn't read as a placeholder when the cache key is made).
        QVERIFY(requestImage(provider.get(), "thumb/icloud%7Cp1?r=a%2Bb", QSize(300, 300))->errorString().isEmpty());
        backend.setThumbnailViewport(10, 120);
        QCOMPARE(provider->thumbnailCacheBytes(), qint64(0));
        auto again = requestImage(provider.get(), "thumb/icloud%7Cp0?r=0", QSize(120, 120));
        QVERIFY(provider->thumbnailCacheBytes() > 0);

        // Viewer images go into their own cache, emptied when the viewer closes.
        backend.openViewer(0);
        auto display = requestImage(provider.get(), "display/icloud%7Cp0?r=0", QSize(2560, 2560));
        QVERIFY(display->errorString().isEmpty());
        QCOMPARE(provider->displayCacheBytes(), qint64(400 * 300 * 4));
        const qint64 thumbsBefore = provider->thumbnailCacheBytes();
        backend.closeViewer();
        QCOMPARE(provider->displayCacheBytes(), qint64(0));
        QCOMPARE(provider->thumbnailCacheBytes(), thumbsBefore);

        // Hidden window.
        backend.releaseMemory();
        QCOMPARE(provider->memoryCacheBytes(), qint64(0));
    }

    // F1.2: once the viewer settles, it reads the next and previous photos ahead, in the
    // order it steps through (library, album or filtered view), so
    // stepping onto one shows it from memory. Videos are skipped; a neighbour not on
    // disk is asked of the sidecar at normal priority, and the read-ahead never cancels.
    void viewerPrefetchesItsNeighbours() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        const QString cacheRoot = QDir(dir.filePath("cache")).absolutePath();
        // p0 newest. p3 is a video and p6-p8 have nothing on disk; p1, p4, p5 and p9 are
        // favorites; the album holds p0, p2, p4, p5, p7 and p9.
        const auto colorOf = [](int i) { return QColor::fromHsv(i * 36, 220, 230); };
        const auto onDisk = [](int i) { return i != 3 && (i < 6 || i > 8); };
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 10; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("p%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL - i * 1000;
                a.width = 400;
                a.height = 300;
                if (i == 3)
                    a.flags |= chitra::FlagVideo;
                if (i == 1 || i == 4 || i == 5 || i == 9)
                    a.flags |= chitra::FlagFavorite;
                if (onDisk(i)) {
                    const QString png = dir.filePath(a.assetId + ".png");
                    QVERIFY(writeTestImage(png, colorOf(i), 400, 300));
                    files.insert(a.assetId, png);
                }
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, files));
            QVERIFY(db.upsertAlbum({"icloud", "alb", "PrimarySync", "album", "Trip", "", 0, true, "p0", 6}));
            QVERIFY(db.replaceAlbumAssets("icloud", "alb", {"p0", "p2", "p4", "p5", "p7", "p9"}));
        }

        const QString logPath = dir.filePath("sidecar_cmds.jsonl");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "log_path = ") + QJsonDocument(QJsonArray{logPath}).toJson(QJsonDocument::Compact).mid(1).chopped(1) + QByteArray("\n"
            "def emit(o): sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
            "for raw in sys.stdin:\n"
            "    msg = json.loads(raw)\n"
            "    with open(log_path, 'a') as f: f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'sync_start':\n"
            "        emit({'event': 'catalog_batch', 'deleted': 1})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), 10);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        // The viewer asks for its photo at the window's size; the read-ahead follows it.
        const QSize viewSize(200, 150);
        const qint64 imageBytes = 200 * 150 * 4;
        const auto displayId = [](int i) { return QString("display/icloud%7Cp%1?r=0").arg(i); };
        const auto showCurrent = [&] {
            const QString current = backend.viewerAsset().value("assetId").toString();
            auto response = requestImage(provider.get(), displayId(current.mid(1).toInt()), viewSize);
            QVERIFY(response->errorString().isEmpty());
        };
        // Which photos are in memory: each display file on disk turns black, so only a
        // photo read ahead still comes back in its own color.
        const auto displayFile = [&](int i) {
            return QDir(cacheRoot).filePath(chitra::CacheManager::shardedRelPath(
                chitra::CacheTier::Display, QString("icloud|p%1").arg(i), "png"));
        };
        const auto near = [](const QColor &a, const QColor &b) {
            return qAbs(a.red() - b.red()) <= 2 && qAbs(a.green() - b.green()) <= 2 && qAbs(a.blue() - b.blue()) <= 2;
        };
        const auto checkPrefetched = [&](const QList<int> &ahead, const QList<int> &notAhead) {
            // The photo on screen and the neighbours read ahead.
            QTRY_COMPARE(provider->displayCacheBytes(), imageBytes * (1 + ahead.size()));
            for (int i = 0; i < 10; ++i) {
                if (onDisk(i))
                    QVERIFY(writeTestImage(displayFile(i), Qt::black, 400, 300));
            }
            for (int i : ahead) {
                auto response = requestImage(provider.get(), displayId(i), viewSize);
                QVERIFY(response->errorString().isEmpty());
                const QImage img = response->textureFactory()->image();
                QCOMPARE(img.size(), viewSize);
                QVERIFY2(near(img.pixelColor(100, 75), colorOf(i)), qPrintable(QString("p%1 was not read ahead").arg(i)));
            }
            for (int i : notAhead) {
                auto response = requestImage(provider.get(), displayId(i), viewSize);
                QVERIFY(response->errorString().isEmpty());
                QVERIFY2(near(response->textureFactory()->image().pixelColor(100, 75), Qt::black),
                         qPrintable(QString("p%1 was read ahead").arg(i)));
            }
            for (int i = 0; i < 10; ++i) {
                if (onDisk(i))
                    QVERIFY(writeTestImage(displayFile(i), colorOf(i), 400, 300));
            }
        };
        const auto logged = [&] {
            QList<QJsonObject> out;
            QFile f(logPath);
            if (f.open(QIODevice::ReadOnly)) {
                for (const QByteArray &line : f.readAll().split('\n')) {
                    if (!line.trimmed().isEmpty())
                        out.push_back(QJsonDocument::fromJson(line).object());
                }
            }
            return out;
        };
        // "fetch display p8 normal", "cancel display p8", ... in the order sent.
        const auto commands = [&](const QString &tier, int from = 0) {
            QStringList out;
            const QList<QJsonObject> all = logged();
            for (int n = from; n < all.size(); ++n) {
                const QJsonObject &m = all.at(n);
                const QString cmd = m.value("cmd").toString();
                if ((cmd != "fetch_assets" && cmd != "cancel_fetches") || m.value("tier").toString() != tier)
                    continue;
                QStringList ids;
                for (const QJsonValue &id : m.value("asset_ids").toArray())
                    ids.push_back(id.toString());
                out.push_back(QString("%1 %2 %3 %4").arg(cmd == "fetch_assets" ? "fetch" : "cancel",
                                                          m.value("tier").toString(), ids.join(','),
                                                          m.value("priority").toString()).trimmed());
            }
            return out;
        };

        // Library order: p1's neighbours p2 and p0, and nothing farther.
        QVERIFY(!backend.viewerReadAheadPending());
        backend.openViewer(1);
        QVERIFY(backend.viewerReadAheadPending()); // the bench waits for this before it steps (#379)
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        QTRY_VERIFY(!backend.viewerReadAheadPending());
        QCOMPARE(provider->displayCacheBytes(), 3 * imageBytes);
        checkPrefetched({2, 0}, {4, 5});
        if (QTest::currentTestFailed())
            return;
        backend.closeViewer();
        // p2's next is p3, a video: only p1 is read ahead.
        backend.openViewer(2);
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        checkPrefetched({1}, {0, 4});
        if (QTest::currentTestFailed())
            return;

        // Five quick steps (a held arrow key) read ahead only where they stop: p7, whose
        // neighbours p8 and p6 are fetched after the photo on screen. Jumping away, stepping
        // and closing cancel none of them: they download behind everything the user waits
        // for, and a step onto one asks for it at high priority.
        const auto displayCommands = [&](int from) { return commands("display", from); };
        const int mark = logged().size();
        for (int n = 0; n < 5; ++n)
            backend.stepViewer(1);
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QString("p7"));
        QStringList expected = {"fetch display p3 high", "fetch display p4 high", "fetch display p5 high",
                                "fetch display p6 high", "fetch display p7 high",
                                "fetch display p8 normal", "fetch display p6 normal"};
        QTRY_COMPARE(displayCommands(mark), expected);
        backend.openViewer(0); // p1, its only neighbour, is on disk
        expected += "fetch display p0 high";
        QTRY_COMPARE(displayCommands(mark), expected);
        backend.openViewer(7);
        expected += QStringList{"fetch display p7 high", "fetch display p8 normal", "fetch display p6 normal"};
        QTRY_COMPARE(displayCommands(mark), expected);
        backend.stepViewer(1); // p8: p9 is on disk, p7 isn't
        expected += QStringList{"fetch display p8 high", "fetch display p7 normal"};
        QTRY_COMPARE(displayCommands(mark), expected);
        // A read-ahead download still on its way to the sidecar when the viewer closes is
        // dropped. With no events run, the pool's request for p6 waits until after the close.
        chitra::LightAsset p6;
        p6.sourceId = "icloud";
        p6.assetId = "p6";
        provider->prefetchDisplay("image://chitra/display/icloud%7Cp8?r=0", {{"image://chitra/display/icloud%7Cp6?r=0", p6}});
        QThread::msleep(200);
        backend.closeViewer();
        QCOMPARE(provider->displayCacheBytes(), qint64(0));
        QTest::qWait(300); // past the settle delay: nothing more is asked for
        QCOMPARE(displayCommands(mark), expected);

        // An album steps through its own photos: p0, p2, p4, p5, p7, p9.
        backend.openAlbum("icloud", "alb");
        QTRY_COMPARE(backend.totalCount(), 6);
        backend.openViewer(2);
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QString("p4"));
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        checkPrefetched({5, 2}, {0, 1});
        if (QTest::currentTestFailed())
            return;
        backend.closeViewer();

        // So does a filtered view: the favorites p1, p4, p5 and p9.
        backend.setView("favorites");
        QTRY_COMPARE(backend.totalCount(), 4);
        backend.openViewer(1);
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QString("p4"));
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        checkPrefetched({5, 1}, {9, 2});
        if (QTest::currentTestFailed())
            return;
        backend.closeViewer();

        // A Places list is not read ahead: it keeps copies of its photos, and the URLs the
        // viewer asks for them by, from when it opened, so a sync since could leave old
        // pixels in memory under them.
        backend.openViewerForKeys({"icloud|p9", "icloud|p0", "icloud|p5", "icloud|p2"}, 1);
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QString("p0"));
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        QTest::qWait(300); // past the settle delay
        checkPrefetched({}, {9, 5});
        if (QTest::currentTestFailed())
            return;
        backend.closeViewer();

        // Hiding the window drops the pair, and nothing is read ahead while it is hidden,
        // even when a sync replaces the photo on screen. p7's neighbours p8 and p6 and p7's
        // replacement's are not on disk, so any read-ahead would fetch them.
        backend.setView("all");
        QTRY_COMPARE(backend.totalCount(), 10);
        const int hiddenMark = logged().size();
        backend.openViewer(7);
        backend.releaseMemory();
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'p7';"));
        backend.refreshNow();
        QTRY_VERIFY(backend.viewerAsset().value("assetId").toString() != "p7");
        QTest::qWait(300); // past the settle delay
        for (const QString &command : displayCommands(hiddenMark))
            QVERIFY2(!command.endsWith(" normal"), qPrintable(command));
        QCOMPARE(provider->displayCacheBytes(), qint64(0));
        backend.closeViewer();

        // A sync that empties the view closes the viewer by itself, and its decoded
        // images go with it, as when the user closes it.
        backend.openAlbum("icloud", "alb");
        QTRY_COMPARE(backend.totalCount(), 5); // p7 is gone
        backend.openViewer(2);
        showCurrent();
        if (QTest::currentTestFailed())
            return;
        QTRY_COMPARE(provider->displayCacheBytes(), 3 * imageBytes);
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(fixtures::seedAssets(db, "icloud", {}));
        }
        backend.refreshNow();
        QTRY_VERIFY(!backend.viewerOpen());
        QCOMPARE(provider->displayCacheBytes(), qint64(0));

        // The video was never read ahead: its data only when it was on screen, its still never.
        for (const QString &command : commands("video"))
            QVERIFY2(command.endsWith(" high") || command.startsWith("cancel"), qPrintable(command));
        QVERIFY(!commands("display").contains("fetch display p3 normal"));
    }

    // F1.2: with images so big that only two fit in the viewer cache, the read-ahead
    // keeps the photo the user is stepping towards beside the one on screen, and doesn't
    // read the one behind, which would push either out of memory.
    void viewerReadAheadKeepsThePhotoOnScreenWhenImagesAreLarge() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QSize big(2600, 2000); // 20.8 MB decoded: under half the 48 MiB cache
        // b4 is a little taller, so the cache's size tells whether it is in memory.
        const auto sizeOf = [&](int i) { return i == 4 ? QSize(2600, 2010) : big; };
        const auto colorOf = [](int i) { return QColor::fromHsv(i * 60, 220, 230); };
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 5; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("b%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL - i * 1000;
                a.width = sizeOf(i).width();
                a.height = sizeOf(i).height();
                const QString png = dir.filePath(a.assetId + ".png");
                QVERIFY(writeTestImage(png, colorOf(i), a.width, a.height));
                files.insert(a.assetId, png);
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, files));
        }
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), 5);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        const qint64 imageBytes = qint64(big.width()) * big.height() * 4;
        QVERIFY(3 * imageBytes > chitra::ThumbImageProvider::kDisplayBudgetBytes);

        backend.openViewer(2);
        QVERIFY(requestImage(provider.get(), "display/icloud%7Cb2?r=0", big)->errorString().isEmpty());
        QTRY_COMPARE(provider->displayCacheBytes(), 2 * imageBytes);
        // b3 is the one read ahead: its file on disk, here turned black, isn't read again.
        const auto paintDisplayFile = [&](int i, const QColor &color) {
            return writeTestImage(QDir(dir.filePath("cache")).filePath(chitra::CacheManager::shardedRelPath(
                                      chitra::CacheTier::Display, QString("icloud|b%1").arg(i), "png")),
                                  color, sizeOf(i).width(), sizeOf(i).height());
        };
        QVERIFY(paintDisplayFile(3, Qt::black));
        backend.stepViewer(1);
        auto next = requestImage(provider.get(), "display/icloud%7Cb3?r=0", big);
        QCOMPARE(next->textureFactory()->image().pixelColor(10, 10).rgb(), colorOf(3).rgb());
        // Stepping forward, b4 comes in beside b3 and takes the place of b2, the one behind,
        // which isn't read back (that would push b3 or b4 out).
        const qint64 b4Bytes = qint64(sizeOf(4).width()) * sizeOf(4).height() * 4;
        QTRY_COMPARE(provider->displayCacheBytes(), imageBytes + b4Bytes);
        QVERIFY(paintDisplayFile(4, Qt::black));
        QVERIFY(paintDisplayFile(2, Qt::black));
        auto ahead = requestImage(provider.get(), "display/icloud%7Cb4?r=0", big);
        QCOMPARE(ahead->textureFactory()->image().pixelColor(10, 10).rgb(), colorOf(4).rgb());
        auto behind = requestImage(provider.get(), "display/icloud%7Cb2?r=0", big);
        QCOMPARE(behind->textureFactory()->image().pixelColor(10, 10).rgb(), QColor(Qt::black).rgb());
        backend.closeViewer();
    }

    // F1.2: signed out, a neighbour not on disk can't download. The read-ahead is only a
    // guess, so it asks for nothing and logs no failure (the log keeps 200 lines).
    // A slideshow reads its own next photo ahead, at the screen's size: the viewer's
    // read-ahead of both neighbours would only download and decode more.
    void slideshowLeavesTheViewersReadAheadOff() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 4; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("s%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL - i * 1000;
                a.width = 400;
                a.height = 300;
                assets.push_back(a);
            }
            const QString png = dir.filePath("s1.png"); // only s1 is on disk
            QVERIFY(writeTestImage(png, Qt::red, 400, 300));
            files.insert("s1", png);
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, files));
        }
        const QString logPath = dir.filePath("sidecar_cmds.jsonl");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "log_path = ") + QJsonDocument(QJsonArray{logPath}).toJson(QJsonDocument::Compact).mid(1).chopped(1) + QByteArray("\n"
            "def emit(o): sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
            "for raw in sys.stdin:\n"
            "    msg = json.loads(raw)\n"
            "    with open(log_path, 'a') as f: f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), 4);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        const auto fetched = [&](const char *assetId) {
            QFile log(logPath);
            if (!log.open(QIODevice::ReadOnly))
                return false;
            for (const QByteArray &line : log.readAll().split('\n')) {
                const QJsonObject msg = QJsonDocument::fromJson(line).object();
                if (msg.value("cmd") == "fetch_assets" && msg.value("tier") == "display"
                    && msg.value("asset_ids").toArray().contains(QString::fromLatin1(assetId)))
                    return true;
            }
            return false;
        };

        // The viewer on s1, then a slideshow from it: s0 and s2 are not read ahead.
        backend.openViewer(1);
        backend.startSlideshow();
        QVERIFY(backend.slideshowRunning());
        QVERIFY(requestImage(provider.get(), "display/icloud%7Cs1?r=0", QSize(200, 150))->errorString().isEmpty());
        QTest::qWait(300); // past the settle delay
        QVERIFY(!fetched("s0") && !fetched("s2"));

        // The slideshow moves the viewer on to s2, which it fetches; s3 is not read ahead.
        backend.stepViewer(1);
        QTRY_VERIFY(fetched("s2"));
        QTest::qWait(300);
        QVERIFY(!fetched("s3"));

        // Without a slideshow, a step reads the neighbours ahead (the control).
        backend.stopSlideshow();
        backend.stepViewer(-1);
        QVERIFY(requestImage(provider.get(), "display/icloud%7Cs1?r=0", QSize(200, 150))->errorString().isEmpty());
        QTRY_VERIFY(fetched("s0"));
    }

    void viewerReadAheadStaysQuietWhenNothingCanDownload() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < 2; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("q%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20260301;
                a.captureEpochMs = 1772366400000LL - i * 1000;
                a.width = 400;
                a.height = 300;
                assets.push_back(a);
            }
            const QString png = dir.filePath("q0.png"); // q1 has nothing on disk
            QVERIFY(writeTestImage(png, Qt::red, 400, 300));
            files.insert("q0", png);
            QVERIFY(fixtures::seedAssets(db, "icloud", assets, files));
        }
        const QString logPath = dir.filePath("sidecar_cmds.jsonl");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "log_path = ") + QJsonDocument(QJsonArray{logPath}).toJson(QJsonDocument::Compact).mid(1).chopped(1) + QByteArray("\n"
            "def emit(o): sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
            "for raw in sys.stdin:\n"
            "    msg = json.loads(raw)\n"
            "    with open(log_path, 'a') as f: f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'needs_login', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), 2);
        QTRY_COMPARE(backend.authState(), QString("needs_login"));
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        backend.openViewer(0);
        QVERIFY(requestImage(provider.get(), "display/icloud%7Cq0?r=0", QSize(200, 150))->errorString().isEmpty());
        QTest::qWait(300); // past the settle delay
        QVERIFY2(!backend.debugLogs().join('\n').contains("icloud|q1"), qPrintable(backend.debugLogs().join('\n')));
        QFile log(logPath);
        QVERIFY(!log.open(QIODevice::ReadOnly) || !log.readAll().contains("fetch_assets"));
        backend.closeViewer();
    }

    // F0.8c: once the heap has no room, blocks of 64 KiB and up get their own mapping
    // (and go back to the OS when freed) instead of growing the heap, even after a big
    // block was freed, which raises glibc's default threshold. Checked in a fresh
    // process (see allocatorProbe above), with and without the tuning.
    void allocatorGivesLargeBlocksTheirOwnMapping() {
#if defined(__SANITIZE_ADDRESS__)
        QSKIP("AddressSanitizer replaces malloc, so glibc's mmap threshold doesn't apply");
#endif
        auto run = [](const char *mode) {
            QProcess child;
            auto env = QProcessEnvironment::systemEnvironment();
            env.insert("CHITRA_TEST_ALLOCATOR_PROBE", mode);
            child.setProcessEnvironment(env);
            child.start(QCoreApplication::applicationFilePath(), {"-silent"});
            child.waitForFinished(10000);
            return child.exitCode();
        };
        QCOMPARE(run("tuned"), 0);   // the 4 MiB block was mmapped
        QCOMPARE(run("default"), 1); // without tuning it grew the heap: the probe discriminates
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    // Secondary text is drawn in muted, so it has to read on the background
    // whatever the theme meant by it. The palettes are Omarchy's own.
    void themeMutedReadsOnTheBackground_data() {
        QTest::addColumn<QByteArray>("toml");
        QTest::addColumn<bool>("kept");
        QTest::newRow("rose-pine: light, pale muted")
            << QByteArray("mode = \"light\"\nbackground = \"#faf4ed\"\nforeground = \"#575279\"\nmuted = \"#cecacd\"\n") << false;
        QTest::newRow("catppuccin-latte: light, pale muted")
            << QByteArray("mode = \"light\"\nbackground = \"#eff1f5\"\nforeground = \"#4c4f69\"\nmuted = \"#acb0be\"\n") << false;
        QTest::newRow("flexoki-light: light, pale muted")
            << QByteArray("mode = \"light\"\nbackground = \"#FFFCF0\"\nforeground = \"#100F0F\"\nmuted = \"#B7B5AC\"\n") << false;
        QTest::newRow("light, soft foreground, no muted")
            << QByteArray("mode = \"light\"\nbackground = \"#eff1f5\"\nforeground = \"#4c4f69\"\n") << false;
        QTest::newRow("tokyo-night: dark, dim muted")
            << QByteArray("mode = \"dark\"\nbackground = \"#1a1b26\"\nforeground = \"#a9b1d6\"\nmuted = \"#414868\"\n") << false;
        QTest::newRow("starship: dark, readable muted is kept")
            << QByteArray("mode = \"dark\"\nbackground = \"#1c1c1e\"\nforeground = \"#f5f5f7\"\nmuted = \"#8e8e93\"\n") << true;
        QTest::newRow("light, readable muted is kept")
            << QByteArray("mode = \"light\"\nbackground = \"#f6f6f8\"\nforeground = \"#18181b\"\nmuted = \"#585862\"\n") << true;
    }

    void themeMutedReadsOnTheBackground() {
        QFETCH(QByteArray, toml);
        QFETCH(bool, kept);
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("colors.toml"), toml));
        const auto colors = Theme::readThemeColors(dir.filePath("colors.toml")).colors;
        const QColor bg = colors.value("background"), fg = colors.value("foreground"), muted = colors.value("muted");
        auto luminance = [](const QColor &c) {
            auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
            return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
        };
        auto contrast = [&](const QColor &a, const QColor &b) {
            const double la = luminance(a), lb = luminance(b);
            return (std::max(la, lb) + .05) / (std::min(la, lb) + .05);
        };
        QVERIFY2(contrast(muted, bg) >= 4.5, qPrintable(QString("muted %1 on %2 is %3:1")
                                                            .arg(muted.name(), bg.name()).arg(contrast(muted, bg))));
        // Still quieter than primary text.
        QVERIFY2(contrast(muted, bg) < contrast(fg, bg), qPrintable(muted.name()));
        const QRegularExpression given("muted = \"(#[0-9a-fA-F]{6})\"");
        if (kept)
            QCOMPARE(muted, QColor(given.match(QString::fromUtf8(toml)).captured(1)));
    }

    // F0.8c: QML reads theme.colors in many bindings, so the map is built once per
    // palette and shared, and a theme switch still replaces it.
    void themeColorMapIsCachedUntilTheThemeChanges() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "accent = \"#112233\"\nbackground = \"#101010\"\n"));
        Theme theme(dir.path());
        const QVariantMap first = theme.colors();
        QCOMPARE(first.value("accent").value<QColor>(), QColor("#112233"));
        QCOMPARE(first.value("cyan").value<QColor>(), QColor("#7dcfff")); // fallback keys still present
        QVERIFY2(first.isSharedWith(theme.colors()), "colors() rebuilt the map on a plain read");

        QSignalSpy changed(&theme, &Theme::changed);
        QVERIFY(write(dir.path() + "/theme/colors.toml", "accent = \"#445566\"\nbackground = \"#fafafa\"\n"));
        QTRY_VERIFY(changed.count() >= 1);
        const QVariantMap second = theme.colors();
        QCOMPARE(second.value("accent").value<QColor>(), QColor("#445566"));
        QCOMPARE(second.value("background").value<QColor>(), QColor("#fafafa"));
        QVERIFY(!second.isSharedWith(first));
        QVERIFY(second.isSharedWith(theme.colors()));
        QCOMPARE(first.value("accent").value<QColor>(), QColor("#112233")); // old copies are untouched
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"option\": \"decoration:rounding\", \"int\": 4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"option\": \"decoration:rounding\", \"int\": 10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    // #450: hyprctl spawning slowly under load (>500 ms) must not be killed by the hang guard
    // and silently drop a configreloaded refresh.
    void themeWaitsForSlowHyprctlReload() {
        QTemporaryDir dir, hypr;
        const QString command = hypr.filePath("slow-hyprctl");
        QVERIFY(write(command, "#!/bin/bash\nsleep 0.7\ncat '" + hypr.path().toUtf8() + "/response.json'\n"));
        QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QVERIFY(write(hypr.filePath("response.json"), "{\"option\": \"decoration:rounding\", \"int\": 12}"));

        Theme theme(dir.path(), nullptr, command);
        QTRY_COMPARE_WITH_TIMEOUT(theme.radius(), 12, 8000);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"option\": \"decoration:rounding\", \"int\": 4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"option\": \"decoration:rounding\", \"int\": 8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    // #182: WheelScroller undoes Omarchy's touchpad scroll_factor of 0.4, and only a
    // factor Hyprland reports. One hyprctl batch answers both options, one JSON object
    // each, and is asked again when Hyprland reloads its config.
    void themeReadsHyprlandTouchpadScrollFactor() {
        QTemporaryDir dir, hypr;
        Theme plain(dir.path());
        QCOMPARE(plain.touchpadScrollFactor(), 1.0);

        const QString command = fakeHyprctl(hypr.path());
        // The shape Hyprland 0.5x prints for `hyprctl --batch "j/getoption ...;j/getoption ..."`.
        QVERIFY(write(hypr.filePath("response.json"),
                      "{\"option\": \"decoration:rounding\", \"int\": 4, \"set\": true }\n\n\n"
                      "{\"option\": \"input:touchpad:scroll_factor\", \"float\": 0.400000, \"set\": true }\n"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QSignalSpy colors(&theme, &Theme::changed);
        QSignalSpy factor(&theme, &Theme::touchpadScrollFactorChanged);
        QTRY_COMPARE(theme.touchpadScrollFactor(), 0.4);
        QCOMPARE(theme.radius(), 4);
        QCOMPARE(factor.count(), 1);
        QCOMPARE(colors.count(), 1); // the radius: a scroll factor redraws nothing
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);

        // Scroll factors it can't use leave the last good one: an older Hyprland without
        // the option, garbled JSON, nonsense numbers. Each reply also moves the radius,
        // which shows it has been read.
        const QList<QByteArray> unusable{
            "no such option",
            "{\"option\": \"input:touchpad:scroll_factor\", \"float\": 0, \"set\": true }",
            "{\"option\": \"input:touchpad:scroll_factor\", \"float\": -2, \"set\": true }",
            "{\"option\": \"input:touchpad:scroll_factor\", \"int\": 2, \"set\": true }",
            "{\"option\": \"input:touchpad:scroll_factor\", \"float\": \"0.5\"}",
            "{\"option\": \"input:touchpad:scroll_factor\", \"float\": 0.5",
            "",
        };
        int radius = 4;
        for (const QByteArray &reply : unusable) {
            ++radius;
            QVERIFY(write(hypr.filePath("response.json"),
                          "{\"option\": \"decoration:rounding\", \"int\": " + QByteArray::number(radius) + "}\n\n\n"
                              + reply + "\n"));
            hyprland->write("configreloaded>>\n");
            hyprland->flush();
            QTRY_COMPARE(theme.radius(), radius);
            QVERIFY2(theme.touchpadScrollFactor() == 0.4, reply.constData());
        }
        QCOMPARE(factor.count(), 1);

        // Multi-line objects (older hyprctl) in any order, after a reload to stock 1.0.
        QVERIFY(write(hypr.filePath("response.json"),
                      "{\n    \"option\": \"input:touchpad:scroll_factor\",\n    \"float\": 1.000000,\n"
                      "    \"set\": false\n}\n\n{\n    \"option\": \"decoration:rounding\",\n    \"int\": 4\n}\n"));
        hyprland->write("configreloaded>>\n");
        hyprland->flush();
        QTRY_COMPARE(theme.touchpadScrollFactor(), 1.0);
        QCOMPARE(theme.radius(), 4);
        QCOMPARE(factor.count(), 2);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void translatorDetectsSystemLocale() {
        QTemporaryDir dir;
        for (const char *code : {"en", "da", "es", "no", "pt", "pt-BR", "zh-CN", "zh-TW", "ar"})
            QVERIFY(write(dir.path() + "/" + code + ".json", R"({"Save": "X"})"));

        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_CN")), dir.path()), QString("zh-CN"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_SG")), dir.path()), QString("zh-CN"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_TW")), dir.path()), QString("zh-TW"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_HK")), dir.path()), QString("zh-TW"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_Hans_TW")), dir.path()), QString("zh-CN"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_Hant_CN")), dir.path()), QString("zh-TW"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("pt_BR")), dir.path()), QString("pt-BR"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("pt_PT")), dir.path()), QString("pt"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("es_ES")), dir.path()), QString("es"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("es_MX")), dir.path()), QString("es"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("nb_NO")), dir.path()), QString("no"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("ar_AE")), dir.path()), QString("ar"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("da_DK")), dir.path()), QString("da"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("fi_FI")), dir.path()), QString("en"));
    }

    void translatorSpanishPluralCategory() {
        for (const QString &code : {QStringLiteral("es"), QStringLiteral("es-MX")}) {
            QCOMPARE(Translator::pluralCategory(code, 0), QString("other"));
            QCOMPARE(Translator::pluralCategory(code, 1), QString("one"));
            QCOMPARE(Translator::pluralCategory(code, 2), QString("other"));
            QCOMPARE(Translator::pluralCategory(code, 1000000), QString("many"));
        }
    }

    void monthLabelsFollowLocaleOrder() {
        const QDate date(2026, 12, 1);
        const QDate jan(2026, 1, 1);
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("en_US")), date, true), QString("December 2026"));
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("en_US")), date, false), QString("Dec 2026"));
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("ja_JP")), date, true), QString("2026年12月"));
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("zh_CN")), date, true), QString("2026年12月"));
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("zh_TW")), date, false), QString("2026年12月"));
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("ko_KR")), date, true), QString("2026년 12월"));
        // Non-CJK standalone month avoids genitive inflection in Slavic languages.
        const QString ruFull = Translator::formatYearMonth(QLocale(QStringLiteral("ru_RU")), date, true);
        QVERIFY2(ruFull.contains(QStringLiteral("2026")), qPrintable(ruFull));
        QCOMPARE(ruFull, QLocale(QStringLiteral("ru_RU")).standaloneMonthName(12, QLocale::LongFormat) + " 2026");

        // Same-year ranges put the year on the leading endpoint for all year-first locales (CJK & non-CJK).
        QCOMPARE(Translator::formatYearMonthRange(QLocale(QStringLiteral("en_US")), jan, date, false),
                 QString("Jan–Dec 2026"));
        QCOMPARE(Translator::formatYearMonthRange(QLocale(QStringLiteral("ja_JP")), jan, date, false),
                 QString("2026年1月–12月"));
        const QLocale hu(QStringLiteral("hu_HU"));
        QVERIFY(Translator::yearPrecedesMonth(hu));
        QCOMPARE(Translator::formatYearMonthRange(hu, jan, date, false),
                 QStringLiteral("%1–%2").arg(Translator::formatYearMonth(hu, jan, false),
                                             hu.standaloneMonthName(12, QLocale::ShortFormat)));
    }

    void infoPanelReformatsDatesOnLanguageChange() {
        const QLocale savedDefault;
        const auto restore = qScopeGuard([savedDefault] { QLocale::setDefault(savedDefault); });

        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString dbPath = dir.filePath("data/catalog.db");
        chitra::LightAsset a;
        a.sourceId = QStringLiteral("icloud");
        a.assetId = QStringLiteral("p1");
        a.filename = QStringLiteral("IMG_1.JPG");
        a.width = 4000;
        a.height = 3000;
        a.captureEpochMs = QDateTime(QDate(2026, 12, 5), QTime(14, 30), QTimeZone::UTC).toMSecsSinceEpoch();
        a.addedEpochMs = QDateTime(QDate(2026, 12, 6), QTime(9, 0), QTimeZone::UTC).toMSecsSinceEpoch();
        a.localDay = 20261205;
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({QStringLiteral("icloud"), QStringLiteral("icloud"), QStringLiteral("iCloud"), QStringLiteral("{}"), 0, 0}));
            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), {a}));
            QVERIFY(db.upsertAlbum({QStringLiteral("icloud"), QStringLiteral("alb-1"), QStringLiteral("PrimarySync"),
                                    QStringLiteral("album"), QStringLiteral("Trips"), QString(), 0, true, a.assetId, 1}));
        }
        QVERIFY(execSql(dbPath,
                        "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'alb-1', 'p1');"));

        QLocale::setDefault(QLocale(QStringLiteral("en_US")));
        chitra::Backend::Options opts = backendOptions(dir);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), 1);
        backend.openViewer(0);
        chitra::InfoPanel *info = backend.info();
        QTRY_VERIFY(info->details().value(QStringLiteral("ready")).toBool());
        QCOMPARE(info->details().value(QStringLiteral("albums")).toString(), QString("Trips"));
        const QString enDate = info->details().value(QStringLiteral("dateText")).toString();
        const QString enViewerDate = backend.viewerAsset().value(QStringLiteral("dateText")).toString();

        // Simulate thumbnailArrived() evicting m_fetched right before a live language change:
        // Backend::reformatDates() emits viewerChanged() without resetting the Info subject, so
        // published fetched fields (ready, albums) stay intact while both viewer and Info dates reformat.
        info->thumbnailArrived(a.compositeKey());
        QLocale::setDefault(QLocale(QStringLiteral("ja_JP")));
        backend.reformatDates();
        const QString jaDate = info->details().value(QStringLiteral("dateText")).toString();
        const QString jaViewerDate = backend.viewerAsset().value(QStringLiteral("dateText")).toString();
        QVERIFY2(jaDate != enDate, qPrintable(enDate + " vs " + jaDate));
        QVERIFY2(jaDate.contains(QStringLiteral("2026")), qPrintable(jaDate));
        QVERIFY2(jaViewerDate != enViewerDate, qPrintable(enViewerDate + " vs " + jaViewerDate));
        QVERIFY(info->details().value(QStringLiteral("ready")).toBool());
        QCOMPARE(info->details().value(QStringLiteral("albums")).toString(), QString("Trips"));

        chitra::LightAsset b = a;
        b.assetId = QStringLiteral("p2");
        b.captureEpochMs = QDateTime(QDate(2026, 12, 10), QTime(10, 0), QTimeZone::UTC).toMSecsSinceEpoch();
        chitra::GridPhotos both;
        both.add(a);
        both.add(b);
        info->setSelection(both);
        const QString jaRange = info->details().value(QStringLiteral("dateRange")).toString();
        QLocale::setDefault(QLocale(QStringLiteral("de_DE")));
        info->reformatDates();
        const QString deRange = info->details().value(QStringLiteral("dateRange")).toString();
        QVERIFY2(deRange != jaRange, qPrintable(jaRange + " vs " + deRange));
    }

    void sidecarAuthReasonsLocalizeAndFallBack() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString langFile = dir.filePath("language");
        QVERIFY(write(langFile, "da\n"));
        Translator translator(langFile);
        QCoreApplication::installTranslator(&translator);
        const auto uninstall = qScopeGuard([&] { QCoreApplication::removeTranslator(&translator); });

        QCOMPARE(chitra::ICloudSource::localizedError(
                     QStringLiteral("invalid_credentials"), QStringLiteral("raw fallback")),
                 QString("Forkert Apple-konto-e-mail eller adgangskode."));
        QCOMPARE(chitra::ICloudSource::localizedError(
                     QStringLiteral("unknown_future_reason"), QStringLiteral("raw fallback")),
                 QString("raw fallback"));
        QCOMPARE(chitra::ICloudSource::localizedAuthHint(
                     QStringLiteral("sign_in_first"), QStringLiteral("raw hint")),
                 QString("Log ind først."));
        QCOMPARE(chitra::ICloudSource::localizedAuthHint(
                     QStringLiteral("unknown_hint"), QStringLiteral("raw hint")),
                 QString("raw hint"));

        // End-to-end JSONL dispatch through a fake sidecar into Backend + live retranslation.
        const QString fakeSync = dir.filePath("fake-auth-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def send(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        send({'event': 'hello', 'id': msg.get('id'), 'protocol': 8, 'ok': True})\n"
            "        send({'event': 'auth_state', 'state': 'adp_blocked', 'apple_id': 'a@example.com',\n"
            "              'hint': 'raw adp hint', 'hint_code': 'adp_web_access'})\n"
            "    elif cmd == 'auth_login':\n"
            "        if msg.get('password') == 'crash':\n"
            "            sys.exit(3)\n"
            "        if msg.get('password') == 'bad':\n"
            "            send({'event': 'error', 'code': 'auth', 'reason': 'invalid_credentials',\n"
            "                  'message': 'raw cred error'})\n"
            "        else:\n"
            "            send({'event': 'error', 'code': 'auth', 'reason': 'future_reason',\n"
            "                  'message': 'unmapped sidecar message'})\n"
            "            send({'event': 'auth_state', 'state': 'needs_login', 'hint': 'raw custom hint',\n"
            "                  'hint_code': 'future_hint_code'})\n"
            "    elif cmd == 'shutdown':\n"
            "        send({'event': 'shutdown', 'id': msg.get('id'), 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QObject::connect(&translator, &Translator::changed, &backend, &chitra::Backend::reformatDates);

        QTRY_COMPARE(backend.authState(), QString("adp_blocked"));
        QCOMPARE(backend.authHint(),
                 QString("Slå Indstillinger → [Dit navn] → iCloud → Få adgang til iCloud-data på nettet til, og prøv igen."));

        // Live language switch updates the active sidecar auth hint without re-emitting auth_state.
        QVERIFY(write(langFile, "en\n"));
        QTRY_COMPARE(translator.language(), QString("en"));
        QTRY_COMPARE(backend.authHint(),
                     QString("Enable Settings → [Your Name] → iCloud → Access iCloud Data on the Web, then retry."));

        // Switch back to Danish and verify structured error translation + live retranslation + fallback.
        QVERIFY(write(langFile, "da\n"));
        QTRY_COMPARE(translator.language(), QString("da"));
        backend.signIn(QStringLiteral("a@example.com"), QStringLiteral("bad"));
        QTRY_COMPARE(backend.errorMessage(), QString("Forkert Apple-konto-e-mail eller adgangskode."));

        // Live language switch retranslates an active sidecar auth error too.
        QVERIFY(write(langFile, "en\n"));
        QTRY_COMPARE(translator.language(), QString("en"));
        QTRY_COMPARE(backend.errorMessage(), QString("Incorrect Apple Account email or password."));

        QVERIFY(write(langFile, "da\n"));
        QTRY_COMPARE(translator.language(), QString("da"));
        QTRY_COMPARE(backend.errorMessage(), QString("Forkert Apple-konto-e-mail eller adgangskode."));

        backend.signIn(QStringLiteral("a@example.com"), QStringLiteral("other"));
        QTRY_COMPARE(backend.errorMessage(), QString("unmapped sidecar message"));
        QTRY_COMPARE(backend.authHint(), QString("raw custom hint"));

        // A sidecar crash has no structured reason: a language change must neither clear its
        // message nor replace it with the earlier auth error.
        backend.signIn(QStringLiteral("a@example.com"), QStringLiteral("crash"));
        QTRY_VERIFY(backend.errorMessage().contains(QLatin1String("(kode 3)")));
        const QString crashMessage = backend.errorMessage();
        QTRY_COMPARE(backend.authState(), QString("offline"));
        QCOMPARE(backend.authHint(), QString());
        QVERIFY(write(langFile, "en\n"));
        QTRY_COMPARE(translator.language(), QString("en"));
        QCOMPARE(backend.errorMessage(), crashMessage);
        QCOMPARE(backend.authHint(), QString()); // the pre-crash hint must not come back
    }

    void catalogsMatchTheEnglishOne() {
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QFile desktopFile(QFileInfo(QFINDTESTDATA("../share/chitra.desktop")).absoluteFilePath());
        QVERIFY(desktopFile.open(QIODevice::ReadOnly));
        const QString desktopText = QString::fromUtf8(desktopFile.readAll());
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            if (!QFileInfo::exists(QStringLiteral(":/i18n/%1.json").arg(code)))
                problems << code + ": not embedded in :/i18n/";
            if (code != QLatin1String("en")) {
                const QString desktopCode = QString(code).replace('-', '_');
                if (!desktopText.contains(QStringLiteral("\nComment[%1]=").arg(desktopCode)))
                    problems << code + ": missing Comment[" + desktopCode + "]= in share/chitra.desktop";
            }
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = english.begin(); it != english.end(); ++it) {
                if (!catalog.contains(it.key()))
                    problems << code + ": missing translation for: " + it.key();
            }
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowLoadsAndAnswersTheKeyboard() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(writeTestImage(dir.filePath("photos/alpha.png"), Qt::darkGreen, 96, 72));
        QVERIFY(writeTestImage(dir.filePath("photos/beta.png"), Qt::darkBlue, 96, 72));
        QVERIFY(seedPhotoFiles(dir.filePath("data"), {dir.filePath("photos/alpha.png"), dir.filePath("photos/beta.png")}));

        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());

        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 2);

        QQmlApplicationEngine engine;
        engine.addImageProvider(QStringLiteral("chitra"), backend.createImageProvider());
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto *countLbl = item(window->contentItem(), "photoCountLabel");
        QVERIFY(countLbl);
        QCOMPARE(countLbl->property("text").toString(), QString("2 photos"));

        // Enter opens full-window viewer; Right steps; Escape closes viewer.
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerIndex(), 0);

        QTest::keyClick(window, Qt::Key_Right);
        QCOMPARE(backend.viewerIndex(), 1);

        QTest::keyClick(window, Qt::Key_Escape);
        QVERIFY(!backend.viewerOpen());

        // X toggles selection, Escape clears it.
        QTest::keyClick(window, 'X');
        QCOMPARE(backend.selectedCount(), 1);
        QTest::keyClick(window, Qt::Key_Escape);
        QCOMPARE(backend.selectedCount(), 0);

        // S toggles the sidebar.
        auto *sidebar = item(window->contentItem(), "sidebar");
        QVERIFY(sidebar);
        QVERIFY(sidebar->isVisible());
        QTest::keyClick(window, 'S');
        QVERIFY(!sidebar->isVisible());
        QTest::keyClick(window, 'S');
        QVERIFY(sidebar->isVisible());

        // ? opens shortcut help overlay, Escape closes it.
        auto *help = window->findChild<QObject *>("help");
        QVERIFY(help);
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        auto *shortcutRows = item(qvariant_cast<QQuickItem *>(help->property("contentItem")), "shortcutRows");
        QVERIFY(shortcutRows);
        QVERIFY(shortcutKeys(shortcutRows).contains("F"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
    // A failed allocation escaping a test is reported by QTest without the stack that threw
    // it (#345). tests/throw_trace.cpp prints that stack; it must see allocation failures
    // thrown inside libstdc++ (operator new) and inside Qt Core (qBadAlloc) alike.
    void badAllocThrowSiteIsTraced() {
#if defined(__SANITIZE_ADDRESS__)
        QSKIP("AddressSanitizer reports an impossible allocation size instead of throwing");
#else
        volatile qsizetype impossible = qsizetype(1) << 61;
        const int before = chitraBadAllocThrows();
        bool threw = false;
        try {
            std::vector<char> bytes;
            bytes.reserve(size_t(impossible));
        } catch (const std::bad_alloc &) {
            threw = true;
        }
        QVERIFY(threw);
        QCOMPARE(chitraBadAllocThrows(), before + 1);
        threw = false;
        try {
            QByteArray bytes;
            bytes.reserve(impossible);
        } catch (const std::bad_alloc &) {
            threw = true;
        }
        QVERIFY(threw);
        QCOMPARE(chitraBadAllocThrows(), before + 2);
#endif
    }

    void guiWatchdogDetectsStallAndCapturesBacktrace() {
        if (!chitra::GuiWatchdog::isCompiledIn()) {
            // Release build: watchdog compiles to a zero-overhead no-op.
            QVERIFY(!chitra::GuiWatchdog::install(16));
            QVERIFY(!chitra::GuiWatchdog::isActive());
            QCOMPARE(chitra::GuiWatchdog::stallCount(), 0);
            return;
        }

        // Debug build: watchdog catches >16 ms blocks with a symbolized backtrace
        // and stays silent while the event loop is idle.
        QVERIFY(chitra::GuiWatchdog::install(16));
        const auto cleanup = qScopeGuard([] { chitra::GuiWatchdog::uninstall(); });
        QVERIFY(chitra::GuiWatchdog::isActive());
        QCOMPARE(chitra::GuiWatchdog::thresholdMs(), 16);
        chitra::GuiWatchdog::setStage(QStringLiteral("unit-test"));
        chitra::GuiWatchdog::resetStalls();

        // Idle nested event loop waiting in poll() must NOT trigger false stalls.
        QTest::qWait(70);
        QCOMPARE(chitra::GuiWatchdog::stallCount(), 0);

        // Deliberately block the GUI thread for 55 ms inside a named non-inlined function.
        QTimer::singleShot(5, this, [] { chitraTestBlockingGuiOperation(55); });
        QTRY_VERIFY_WITH_TIMEOUT(chitra::GuiWatchdog::stallCount() >= 1, 2000);
        QTest::qWait(30); // let the blocking slot return and update final elapsedMs

        const auto stalls = chitra::GuiWatchdog::stalls();
        QVERIFY(!stalls.isEmpty());
        QCOMPARE(stalls.first().stage, QStringLiteral("unit-test"));
        QVERIFY2(stalls.first().elapsedMs >= 16.0,
                 qPrintable(QStringLiteral("Unexpected elapsedMs: %1").arg(stalls.first().elapsedMs)));
        QVERIFY2(!stalls.first().backtrace.isEmpty(), "Expected non-empty backtrace for GUI stall");
        const QString joinedBt = stalls.first().backtrace.join(QLatin1Char('\n'));
        QVERIFY2(joinedBt.contains(QLatin1String("chitraTestBlockingGuiOperation")),
                 qPrintable(QStringLiteral("Backtrace missing blocking function:\n%1").arg(joinedBt)));

        chitra::GuiWatchdog::resetStalls();
        QCOMPARE(chitra::GuiWatchdog::stallCount(), 0);
        chitra::GuiWatchdog::uninstall();
        QVERIFY(!chitra::GuiWatchdog::isActive());
    }

    void cacheManagerVideoTierSharesOriginalsLruBudget() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 350);

        const QString thumb = cache.storeBytes("k_thumb", chitra::CacheTier::Thumb, "jpg", QByteArray(500, 'T'));
        QVERIFY(QFileInfo::exists(thumb));
        const QString vid1 = cache.storeBytes("icloud|v1", chitra::CacheTier::Video, "mp4", QByteArray(200, 'V'));
        QVERIFY(vid1.contains("/videos/"));
        QVERIFY(QFileInfo::exists(vid1));
        QCOMPARE(cache.originalsTierBytes(), 200);

        QTest::qWait(5);
        const QString vid2 = cache.storeBytes("icloud|v2", chitra::CacheTier::Video, "mov", QByteArray(200, 'M'));
        QVERIFY(QFileInfo::exists(vid2));
        // vid1 should be evicted to keep Tier 2 (Display + Original + Video) <= 350, while Thumb stays pinned.
        QVERIFY(!QFileInfo::exists(vid1));
        QVERIFY(QFileInfo::exists(thumb));
        QCOMPARE(cache.originalsTierBytes(), 200);
        // Diagnostics and the cache limit count videos with the tier they are evicted from.
        const auto usage = chitra::ThumbnailCap::measure(dir.filePath("catalog.db"));
        QVERIFY(usage.ok);
        QCOMPARE(usage.originalsBytes, 200);
        QCOMPARE(usage.thumbBytes, 500);

        // clearOriginalsTier removes Video tier entries too, while keeping Thumb pinned.
        QCOMPARE(cache.clearOriginalsTier(), 1);
        QVERIFY(!QFileInfo::exists(vid2));
        QVERIFY(QFileInfo::exists(thumb));
        QCOMPARE(cache.originalsTierBytes(), 0);
    }

    void backendStreamsMediumVideoAndFallsBackWithoutStaleEvents() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud", "{}", 0, 0}));
            chitra::LightAsset asset;
            asset.sourceId = "icloud";
            asset.assetId = "stream-video";
            asset.filename = "SYNTHETIC.MOV";
            asset.flags = chitra::FlagVideo;
            asset.captureEpochMs = 1796800004000LL;
            asset.localDay = 20261209;
            asset.width = 640;
            asset.height = 480;
            QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
        }
        const QString fake = dir.filePath("stream-sidecar");
        QVERIFY(write(fake, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache = Path(args[args.index('--cache-dir') + 1])\n"
            "def emit(obj): print(json.dumps(obj), flush=True)\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello': emit({'event': 'hello', 'video_streaming': True})\n"
            "    elif cmd == 'auth_resume': emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'open_video':\n"
            "        rid = msg['request_id']\n"
            "        emit({'event': 'video_stream_ready', 'asset_id': msg['asset_id'], 'request_id': rid - 1, 'url': 'http://127.0.0.1:9/stale'})\n"
            "        emit({'event': 'video_stream_ready', 'asset_id': msg['asset_id'], 'request_id': rid, 'url': 'http://127.0.0.1:9/medium'})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'video':\n"
            "        target = cache / 'videos/test.mp4'\n"
            "        target.parent.mkdir(parents=True, exist_ok=True)\n"
            "        target.write_bytes(b'synthetic-video')\n"
            "        emit({'event': 'asset_ready', 'asset_id': 'stream-video', 'tier': 'video', 'rel_path': 'videos/test.mp4'})\n"
            "    elif cmd == 'shutdown': break\n")));
        QVERIFY(QFile::setPermissions(fake, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fake;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        QTRY_COMPARE(backend.viewerMediaUrl(), QString("http://127.0.0.1:9/medium"));
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(!QFileInfo::exists(dir.filePath("cache/videos/test.mp4")));
        backend.fallbackViewerStream();
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QVERIFY(QFileInfo::exists(dir.filePath("cache/videos/test.mp4")));
        backend.closeViewer();
        QVERIFY(backend.viewerMediaUrl().isEmpty());
    }

    // The sidecar finishes the real download behind the stream while the clip plays: the player
    // keeps its source (changing it restarts playback), and the next open plays the cached file.
    void finishedStreamDownloadKeepsPlayingAndIsCachedForNextOpen() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud", "{}", 0, 0}));
            chitra::LightAsset asset;
            asset.sourceId = "icloud";
            asset.assetId = "stream-video";
            asset.filename = "SYNTHETIC.MOV";
            asset.flags = chitra::FlagVideo;
            asset.captureEpochMs = 1796800004000LL;
            asset.localDay = 20261209;
            asset.width = 640;
            asset.height = 480;
            QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
        }
        const QString commands = dir.filePath("commands.log");
        const QString fake = dir.filePath("stream-sidecar");
        QVERIFY(write(fake, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache = Path(args[args.index('--cache-dir') + 1])\n"
            "log = Path('") + commands.toUtf8() + QByteArray("')\n"
            "marker = False\n"
            "def emit(obj): print(json.dumps(obj), flush=True)\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    with log.open('a') as f: f.write(str(cmd) + '\\n')\n"
            "    if cmd == 'hello': emit({'event': 'hello', 'video_streaming': True})\n"
            "    elif cmd == 'auth_resume': emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'open_video':\n"
            "        emit({'event': 'video_stream_ready', 'asset_id': msg['asset_id'], 'request_id': msg['request_id'], 'url': 'http://127.0.0.1:9/medium'})\n"
            "        target = cache / 'videos/test.mp4'\n"
            "        target.parent.mkdir(parents=True, exist_ok=True)\n"
            "        target.write_bytes(b'synthetic-video')\n"
            "        emit({'event': 'asset_ready', 'asset_id': msg['asset_id'], 'tier': 'video', 'rel_path': 'videos/test.mp4'})\n"
            // Events are handled in order: once this marker shows, asset_ready has been handled.
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 7, 'total': 7})\n"
            "        marker = True\n"
            // Reports the open_video count seen so far, after every command sent before it.
            "    elif cmd == 'sync_start' and marker:\n"
            "        n = sum(1 for l in log.read_text().split() if l == 'open_video')\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 100 + n, 'total': 100 + n})\n"
            "    elif cmd == 'shutdown': break\n")));
        QVERIFY(QFile::setPermissions(fake, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fake;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        QTRY_COMPARE(backend.viewerMediaUrl(), QString("http://127.0.0.1:9/medium"));
        QTRY_COMPARE(backend.syncSynced(), 7);
        QCOMPARE(backend.viewerMediaUrl(), QString("http://127.0.0.1:9/medium"));
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(QFileInfo::exists(dir.filePath("cache/videos/test.mp4")));

        backend.closeViewer();
        backend.openViewer(0);
        QVERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QVERIFY(backend.viewerMediaUrl().endsWith("videos/test.mp4"));
        // Commands reach the sidecar in order: its reply to this one reports how many
        // open_video commands preceded it (101 = just the first open).
        backend.refreshNow();
        QTRY_COMPARE(backend.syncSynced(), 101);
    }

    // A fake sidecar that streams "stream-video" from a loopback URL. `after` is Python run after
    // video_stream_ready, in `open_video`: it may write the cache file, emit asset_ready, sign
    // the session out or exit. Every close_video is answered with sync_progress 200 + the number
    // of close_video commands seen so far, so a test can count them.
    static QString writeStreamSidecar(const QTemporaryDir &dir, const QByteArray &after) {
        const QString fake = dir.filePath("stream-sidecar");
        QByteArray body(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache = Path(args[args.index('--cache-dir') + 1])\n"
            "closes = 0\n"
            "def emit(obj): print(json.dumps(obj), flush=True)\n"
            "def finish_download(asset_id):\n"
            "    target = cache / 'videos/test.mp4'\n"
            "    target.parent.mkdir(parents=True, exist_ok=True)\n"
            "    target.write_bytes(b'synthetic-video')\n"
            "    emit({'event': 'asset_ready', 'asset_id': asset_id, 'tier': 'video', 'rel_path': 'videos/test.mp4'})\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello': emit({'event': 'hello', 'video_streaming': True})\n"
            "    elif cmd == 'auth_resume': emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'open_video':\n"
            "        emit({'event': 'video_stream_ready', 'asset_id': msg['asset_id'], 'request_id': msg['request_id'], 'url': 'http://127.0.0.1:9/medium'})\n");
        body += after;
        body += "    elif cmd == 'close_video':\n"
                "        closes += 1\n"
                "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 200 + closes, 'total': 200 + closes})\n"
                "    elif cmd == 'shutdown': break\n";
        write(fake, body);
        QFile::setPermissions(fake, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        return fake;
    }

    static void seedStreamVideo(const QTemporaryDir &dir) {
        QVERIFY(QDir(dir.path()).mkpath("data"));
        chitra::CatalogDb db(dir.filePath("data/catalog.db"));
        QVERIFY(db.open());
        QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud", "{}", 0, 0}));
        chitra::LightAsset asset;
        asset.sourceId = "icloud";
        asset.assetId = "stream-video";
        asset.filename = "SYNTHETIC.MOV";
        asset.flags = chitra::FlagVideo;
        asset.captureEpochMs = 1796800004000LL;
        asset.localDay = 20261209;
        asset.width = 640;
        asset.height = 480;
        QVERIFY(fixtures::seedAssets(db, "icloud", {asset}));
    }

    // Signing out ends downloads that are still pending, but a stream whose download has
    // finished is playing a cached file: it keeps playing, and closing the viewer still
    // releases the sidecar's listener.
    void finishedStreamKeepsPlayingWhenSignedOut() {
        QTemporaryDir dir;
        seedStreamVideo(dir);
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = writeStreamSidecar(dir, QByteArray(
            "        finish_download(msg['asset_id'])\n"
            "        emit({'event': 'auth_state', 'state': 'needs_login', 'hint': ''})\n"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        // Same pipe, in order: the sign-out is handled after the stream and its asset_ready.
        QTRY_COMPARE(backend.authState(), QString("needs_login"));
        QCOMPARE(backend.viewerMediaUrl(), QString("http://127.0.0.1:9/medium"));
        QVERIFY(backend.viewerMediaError().isEmpty());
        QVERIFY(!backend.viewerMediaLoading());
        backend.closeViewer(); // sends close_video: exactly one in total, answered with 201
        QTRY_COMPARE(backend.syncSynced(), 201);
    }

    // The same sign-out while the download is still pending cancels the stream and shows an error.
    void unfinishedStreamStopsWhenSignedOut() {
        QTemporaryDir dir;
        seedStreamVideo(dir);
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = writeStreamSidecar(dir, QByteArray(
            "        emit({'event': 'auth_state', 'state': 'needs_login', 'hint': ''})\n"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        QTRY_COMPARE(backend.authState(), QString("needs_login"));
        QVERIFY(!backend.viewerMediaError().isEmpty());
        QTRY_COMPARE(backend.syncSynced(), 201); // the stream was cancelled: one close_video
    }

    // If the sidecar goes away after the download finished, the viewer plays the cached file
    // (from the start: the player's source changes) instead of going blank with an error.
    void finishedStreamSwitchesToCachedFileWhenSidecarStops() {
        QTemporaryDir dir;
        seedStreamVideo(dir);
        auto opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = writeStreamSidecar(dir, QByteArray(
            "        finish_download(msg['asset_id'])\n"
            "        sys.exit(0)\n"));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.openViewer(0);
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QVERIFY(backend.viewerMediaUrl().endsWith("videos/test.mp4"));
        QVERIFY(backend.viewerMediaError().isEmpty());
        QVERIFY(!backend.viewerMediaLoading());
    }

    // Which viewport thumbnails are still missing is decided on m_ioPool (#338): the cache
    // and catalog lookups never run on the GUI thread, the same uncached thumbnails are
    // requested, and a viewport replaced while a lookup is in flight is never requested.
    void viewportThumbLookupRunsOffTheGuiThread() {
        ViewportThumbFixture fx;
        std::atomic<int> guiCalls{0}, poolCalls{0};
        QThread *gui = QThread::currentThread();
        fx.opts.onViewportThumbLookup = [&] { ++(QThread::currentThread() == gui ? guiCalls : poolCalls); };
        chitra::Backend backend(fx.opts, &fx.picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        const int rows = backend.rowModel()->rowCount();
        backend.prioritizeViewport(0, rows - 1);
        QTRY_VERIFY(!fx.thumbRequests().isEmpty());
        // Newest first; p3 already has its thumbnail, so it is not requested.
        QCOMPARE(fx.thumbRequests(), (QList<QStringList>{{"p6", "p5", "p4", "p2", "p1"}}));
        QCOMPARE(guiCalls.load(), 0);
        QCOMPARE(poolCalls.load(), 1);
    }

    void viewportThumbLookupDropsSupersededViewports() {
        ViewportThumbFixture fx;
        QSemaphore entered, release;
        std::atomic<int> lookups{0};
        std::atomic<bool> hold{true};
        QThread *gui = QThread::currentThread();
        fx.opts.onViewportThumbLookup = [&] {
            ++lookups;
            if (hold && QThread::currentThread() != gui) { // keep a lookup in flight while later viewports are asked for
                entered.release();
                release.tryAcquire(1, 10000);
            }
        };
        chitra::Backend backend(fx.opts, &fx.picker);
        // Never leave the worker parked if an assertion below fails: ~Backend waits for it.
        const auto unpark = qScopeGuard([&] { hold = false; release.release(); });
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        const int rows = backend.rowModel()->rowCount();
        QCOMPARE(rows, 12); // six days: a header and a photo row each, newest first
        backend.prioritizeViewport(0, 1);
        QVERIFY(entered.tryAcquire(1, 10000));
        backend.prioritizeViewport(2, 3); // waits behind the running lookup ...
        backend.prioritizeViewport(rows - 2, rows - 1); // ... and is replaced before it starts
        hold = false;
        release.release();
        QTRY_VERIFY(!fx.thumbRequests().isEmpty());
        // Only the last viewport (the oldest day, p1) went out; the first was dropped, the middle never looked up.
        QCOMPARE(fx.thumbRequests(), (QList<QStringList>{{"p1"}}));
        QCOMPARE(lookups.load(), 2);
        // Opening the viewer drops a lookup in flight: hold one, open the viewer, release it.
        // The next request (p1 again) is then the second thumbnail fetch the sidecar sees, so
        // the held viewport's photos were never requested.
        hold = true;
        backend.prioritizeViewport(0, 1);
        QVERIFY(entered.tryAcquire(1, 10000));
        backend.openViewer(0);
        hold = false;
        release.release();
        QTRY_VERIFY(!backend.viewportLookupPending());
        backend.prioritizeViewport(rows - 2, rows - 1);
        QTRY_COMPARE(fx.thumbRequests().size(), 2);
        QCOMPARE(fx.thumbRequests().last(), (QStringList{"p1"}));
    }

    // Exports and cache eviction share m_ioPool; they must not hold back the visible thumbnails.
    void viewportThumbLookupIgnoresBusyIoPool() {
        ViewportThumbFixture fx;
        QSemaphore started, release;
        fx.opts.onIoPool = [&](QThreadPool *pool) {
            for (int i = 0; i < pool->maxThreadCount(); ++i)
                pool->start([&] { started.release(); release.tryAcquire(1, 20000); });
        };
        chitra::Backend backend(fx.opts, &fx.picker);
        const auto unpark = qScopeGuard([&] { release.release(8); });
        QVERIFY(started.tryAcquire(2, 10000)); // both workers are held
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);
        QTRY_COMPARE(fx.thumbRequests(), (QList<QStringList>{{"p6", "p5", "p4", "p2", "p1"}}));
    }

    // Signing out stops the sidecar's work; a lookup begun before must not queue the old
    // viewport's photos afterwards.
    void viewportThumbLookupDroppedBySignOut() {
        ViewportThumbFixture fx;
        QSemaphore entered, release;
        std::atomic<bool> hold{true};
        QThread *gui = QThread::currentThread();
        fx.opts.onViewportThumbLookup = [&] {
            if (hold && QThread::currentThread() != gui) {
                entered.release();
                release.tryAcquire(1, 10000);
            }
        };
        chitra::Backend backend(fx.opts, &fx.picker);
        const auto unpark = qScopeGuard([&] { hold = false; release.release(); });
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);
        QVERIFY(entered.tryAcquire(1, 10000));
        backend.signOut();
        hold = false;
        release.release();
        QTRY_VERIFY(!backend.viewportLookupPending());
        // A second sign_out is written after anything the first lookup could have sent.
        backend.signOut();
        QTRY_VERIFY(readFile(fx.logPath()).count("\"sign_out\"") >= 2);
        QVERIFY(fx.thumbRequests().isEmpty());
    }

    // The grid is hidden in Years and Months: a lookup in flight there is for nobody.
    void viewportThumbLookupDroppedByYearsView() {
        ViewportThumbFixture fx;
        QSemaphore entered, release;
        std::atomic<bool> hold{true};
        QThread *gui = QThread::currentThread();
        fx.opts.onViewportThumbLookup = [&] {
            if (hold && QThread::currentThread() != gui) {
                entered.release();
                release.tryAcquire(1, 10000);
            }
        };
        chitra::Backend backend(fx.opts, &fx.picker);
        const auto unpark = qScopeGuard([&] { hold = false; release.release(); });
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);
        QVERIFY(entered.tryAcquire(1, 10000));
        backend.setGridGranularity("years");
        hold = false;
        release.release();
        QTRY_VERIFY(!backend.viewportLookupPending());
        backend.signOut(); // ordered marker after anything the lookup could have sent
        QTRY_VERIFY(readFile(fx.logPath()).contains("\"sign_out\""));
        QVERIFY(fx.thumbRequests().isEmpty());
    }

    void backendVideoAndLivePhotoViewerLifecycle() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        QVERIFY(QDir(dir.path()).mkpath("cache"));
        QVERIFY(QDir(dir.path()).mkpath("files"));

        // A video and a Live Photo (still + companion clip) that are already downloaded.
        const QString cachedVidFile = dir.filePath("files/clip.mp4");
        const QString cachedLiveImg = dir.filePath("files/IMG_1001.png");
        QVERIFY(write(cachedVidFile, "fake-cached-mp4"));
        QVERIFY(writeTestImage(cachedLiveImg, Qt::darkCyan, 64, 48));
        QString cachedVidPath, cachedLiveMov;

        // Seed iCloud videos and Live Photos: two still to download, two already cached.
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo icloud{"icloud", "icloud", "iCloud Photos", "{}", 0, 0};
            QVERIFY(db.upsertSource(icloud));

            chitra::LightAsset cloudVid;
            cloudVid.sourceId = "icloud";
            cloudVid.assetId = "vid-cloud";
            cloudVid.filename = "CLOUD.MOV";
            cloudVid.captureEpochMs = 1760000004000LL;
            cloudVid.localDay = 20251009;
            cloudVid.originalChecksum = "orig_vid_cs";
            cloudVid.flags = chitra::FlagVideo;

            chitra::LightAsset cloudLive;
            cloudLive.sourceId = "icloud";
            cloudLive.assetId = "live-cloud";
            cloudLive.filename = "LIVE.HEIC";
            cloudLive.captureEpochMs = 1760000003000LL;
            cloudLive.localDay = 20251009;
            cloudLive.flags = chitra::FlagLivePhoto;

            chitra::LightAsset cachedVid;
            cachedVid.sourceId = "icloud";
            cachedVid.assetId = "vid-cached";
            cachedVid.filename = "clip.mp4";
            cachedVid.captureEpochMs = 1760000002000LL;
            cachedVid.localDay = 20251009;
            cachedVid.flags = chitra::FlagVideo;

            chitra::LightAsset cachedLive;
            cachedLive.sourceId = "icloud";
            cachedLive.assetId = "live-cached";
            cachedLive.filename = "IMG_1001.png";
            cachedLive.captureEpochMs = 1760000001000LL;
            cachedLive.localDay = 20251009;
            cachedLive.flags = chitra::FlagLivePhoto;

            QVERIFY(fixtures::seedAssets(db, "icloud", {cloudVid, cloudLive, cachedVid, cachedLive},
                                         {{"vid-cached", cachedVidFile}, {"live-cached", cachedLiveImg}}));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            cachedVidPath = cache.lookupPath(cachedVid.compositeKey(), chitra::CacheTier::Video, false);
            cachedLiveMov = cache.storeBytes(cachedLive.compositeKey(), chitra::CacheTier::Video, "mov", "fake-live-mov");
            QVERIFY(!cachedVidPath.isEmpty() && !cachedLiveMov.isEmpty());

            // The fixture helper leaves is_live_photo at 0.
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open(dir.filePath("data/catalog.db").toUtf8().constData(), &raw), SQLITE_OK);
            QCOMPARE(sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id IN ('live-cloud', 'live-cached');",
                                  nullptr, nullptr, nullptr), SQLITE_OK);
            sqlite3_close(raw);
        }

        // Fake sidecar: fails first video fetch for vid-cloud, succeeds on retry; succeeds for live-cloud;
        // logs every command so we can verify cancel_fetches(tier="video") too.
        const QString cmdLogPath = dir.filePath("sidecar_cmds.jsonl");
        const QString fakeSync = dir.filePath("fake-sync");
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "log_path = Path(") + QByteArray("\"" + cmdLogPath.toUtf8() + "\"") + QByteArray(")\n"
            "vid_attempts = 0\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    with open(log_path, 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        tier = msg.get('tier')\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            if tier == 'video' and aid == 'vid-cloud':\n"
            "                vid_attempts += 1\n"
            "                if vid_attempts == 1:\n"
            "                    emit({'event': 'asset_failed', 'asset_id': aid, 'tier': 'video', 'reason': 'Transient CDN error'})\n"
            "                else:\n"
            "                    emit({'event': 'asset_progress', 'asset_id': aid, 'tier': 'video', 'received': 5242880, 'total': 10485760})\n"
            "                    rel = 'videos/aa/bb/vid-cloud.mp4'\n"
            "                    p = cache_dir / rel\n"
            "                    p.parent.mkdir(parents=True, exist_ok=True)\n"
            "                    p.write_bytes(b'fake-mp4-data')\n"
            "                    emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'video', 'cache_key': 'icloud|vid-cloud', 'rel_path': rel})\n"
            "            elif tier == 'video' and aid == 'live-cloud':\n"
            "                rel = 'videos/cc/dd/live-cloud.mov'\n"
            "                p = cache_dir / rel\n"
            "                p.parent.mkdir(parents=True, exist_ok=True)\n"
            "                p.write_bytes(b'fake-live-mov')\n"
            "                emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'video', 'cache_key': 'icloud|live-cloud', 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n");
        QVERIFY(write(fakeSync, script));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 4);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        // Prioritize grid viewport thumbs first, then open viewer -> stale viewport thumbs are cancelled.
        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);
        // The cache check runs off the GUI thread, so the thumbnails are requested a moment later.
        QTRY_VERIFY(QFileInfo::exists(cmdLogPath));
        QTRY_VERIFY(readFile(cmdLogPath).contains("\"tier\": \"thumb\""));

        // 1. Open iCloud video (index 0): fails first attempt -> viewerMediaError set; retry -> succeeds!
        backend.openViewer(0);
        QTRY_COMPARE(backend.viewerMediaError(), QString("Transient CDN error"));
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaUrl().isEmpty());

        QTRY_VERIFY(QFileInfo::exists(cmdLogPath));
        {
            QFile logFile(cmdLogPath);
            QVERIFY(logFile.open(QIODevice::ReadOnly));
            const QByteArray logged = logFile.readAll();
            QVERIFY2(logged.contains("\"cmd\": \"cancel_fetches\"") && logged.contains("\"tier\": \"thumb\""),
                     logged.constData());
        }

        backend.retryViewerMedia();
        QTRY_VERIFY(!backend.viewerMediaUrl().isEmpty());
        QVERIFY(backend.viewerMediaError().isEmpty());
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaUrl().endsWith("vid-cloud.mp4"));

        // 2. Step to iCloud Live Photo (index 1): stays paused until user triggers Live playback.
        backend.stepViewer(1);
        QVERIFY(!backend.viewerLivePlaying());
        QTRY_VERIFY(backend.viewerMediaUrl().endsWith("live-cloud.mov"));
        QVERIFY(!backend.viewerLivePlaying());
        backend.startLivePhotoPlayback();
        QVERIFY(backend.viewerLivePlaying());
        backend.stopLivePhotoPlayback();
        QVERIFY(!backend.viewerLivePlaying());

        // 3. Step to a downloaded video (index 2): plays its cached file immediately.
        backend.stepViewer(1);
        QCOMPARE(backend.viewerMediaUrl(), QUrl::fromLocalFile(cachedVidPath).toString());
        QVERIFY(backend.viewerMediaError().isEmpty());

        // 4. Step to a downloaded Live Photo (index 3): finds its cached clip and plays on toggle.
        backend.stepViewer(1);
        QCOMPARE(backend.viewerMediaUrl(), QUrl::fromLocalFile(cachedLiveMov).toString());
        QVERIFY(!backend.viewerLivePlaying());
        backend.toggleLivePhotoPlayback();
        QVERIFY(backend.viewerLivePlaying());
        backend.toggleLivePhotoPlayback();
        QVERIFY(!backend.viewerLivePlaying());

        // 5. Close viewer clears media state completely.
        backend.closeViewer();
        QVERIFY(backend.viewerMediaUrl().isEmpty());
        QVERIFY(!backend.viewerLivePlaying());
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaError().isEmpty());
    }

    // Album queries must walk an album's memberships and look each photo up by key,
    // never the whole library per album. Without ANALYZE statistics SQLite picked the
    // library index instead, taking hundreds of ms per album list on large libraries.
    // With 120k photos and 40 tiny albums the right plan takes about a millisecond and
    // the wrong one about a second on any machine, so the limits here hold under sanitizers too.
    void albumQueriesScaleWithAlbumSizeNotLibrarySize() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        {
            chitra::CatalogDb schema(dbPath);
            QVERIFY(schema.open());
        }
        constexpr int kPhotos = 120000;
        constexpr int kAlbums = 40;
        sqlite3 *raw = nullptr;
        QCOMPARE(sqlite3_open(dbPath.toUtf8().constData(), &raw), SQLITE_OK);
        auto closeRaw = qScopeGuard([&raw] { sqlite3_close(raw); });
        // Plain concatenation: QString::arg would also eat printf's %06d.
        const QByteArray photos = QByteArray::number(kPhotos);
        const QByteArray albumCount = QByteArray::number(kAlbums);
        const QByteArray fill = QByteArray(
            "BEGIN;"
            "INSERT INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms) "
            "  VALUES ('icloud', 'icloud', 'iCloud Photos', '{}', 0);"
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < " + photos + ") "
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
            "                    is_hidden, is_deleted) "
            "SELECT 'icloud', printf('p%06d', i), 'PrimarySync', '', 1700000000000 + i * 60000, "
            "       20230101 + (i / 1000), i % 97 = 0, i % 89 = 0 FROM n;"
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < " + albumCount + ") "
            "INSERT INTO albums (source_id, album_id, zone_name, kind, title, position, cover_asset_id, item_count) "
            "SELECT 'icloud', printf('a%02d', i), 'PrimarySync', 'album', printf('Album %02d', i), i, '', 5 FROM n;"
            // Album i holds photos i*1000 .. i*1000+4: (i*1000) % 97 or % 89 hides a few.
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < " + albumCount + " * 5) "
            "INSERT INTO album_assets (source_id, album_id, asset_id, position, added_epoch_ms) "
            "SELECT 'icloud', printf('a%02d', i / 5), printf('p%06d', (i / 5) * 1000 + i % 5), i % 5, 0 FROM n;"
            "COMMIT;");
        char *err = nullptr;
        QVERIFY2(sqlite3_exec(raw, fill.constData(), nullptr, nullptr, &err) == SQLITE_OK, err);

        // Expected live members per album, straight from the fill rule.
        auto liveMembers = [](int album) {
            int live = 0;
            for (int k = 0; k < 5; ++k) {
                const int i = album * 1000 + k;
                live += (i % 97 != 0 && i % 89 != 0);
            }
            return live;
        };

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        auto bestOf3 = [](const std::function<void()> &fn) {
            qint64 best = std::numeric_limits<qint64>::max();
            for (int r = 0; r < 3; ++r) {
                QElapsedTimer t;
                t.start();
                fn();
                best = qMin(best, t.nsecsElapsed());
            }
            return double(best) / 1e6;
        };

        QVector<chitra::AlbumInfo> albums;
        const double listMs = bestOf3([&] { albums = db.listAlbums(); });
        QCOMPARE(albums.size(), kAlbums);
        for (const chitra::AlbumInfo &a : albums)
            QCOMPARE(a.itemCount, liveMembers(a.albumId.mid(1).toInt()));
        QVERIFY2(listMs < 250.0, qPrintable(QStringLiteral("listAlbums took %1 ms").arg(listMs)));

        chitra::CatalogFilter filter;
        filter.albumSourceId = QStringLiteral("icloud");
        filter.albumId = QStringLiteral("a00"); // photo 0 is hidden and deleted: 4 live
        int streamed = 0;
        const double streamMs = bestOf3([&] {
            streamed = 0;
            QVERIFY(db.streamGridAssets(filter, -1, [&streamed](const chitra::GridAssetRow &) { ++streamed; return true; }));
        });
        QCOMPARE(streamed, liveMembers(0));
        int dayTotal = 0;
        const double daysMs = bestOf3([&] {
            dayTotal = 0;
            for (const auto &d : db.loadDayCounts(filter))
                dayTotal += d.second;
        });
        QCOMPARE(dayTotal, liveMembers(0));
        int counted = 0;
        const double countMs = bestOf3([&] { counted = db.countAssetsForFilter(filter); });
        QCOMPARE(counted, liveMembers(0));
        // One album against the whole library index costs ~30 ms here and far more at 300k.
        QVERIFY2(streamMs < 15.0 && daysMs < 15.0 && countMs < 15.0,
                 qPrintable(QStringLiteral("album stream %1 ms, day counts %2 ms, count %3 ms")
                                .arg(streamMs).arg(daysMs).arg(countMs)));
    }

    // #51: library views leave out Shared Albums. Testing each row's source_id made the
    // startup counts look up every library row in the table, since their covering indexes
    // have no source_id (at 300k, the geo count went from ~5 ms to ~200 ms). The counts must
    // read about as many pages as a library without Shared Albums, and give the same numbers.
    void libraryCountsSkipSharedAlbumsWithoutReadingEveryRow() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        {
            chitra::CatalogDb schema(dbPath);
            QVERIFY(schema.open());
        }
        // Library rows go in out of day and latitude order, as a synced library's do, so
        // following an index visits the table's pages in no particular order. The Shared
        // Albums share some of the library's days and have a day of their own.
        QVERIFY(execSql(dbPath,
            "BEGIN;"
            "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
            "  ('icloud_shared', 'icloud_shared', 'Shared Albums');"
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < 20000) "
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
            "  added_epoch_ms, is_favorite, is_hidden, is_deleted, has_adjustments, latitude, longitude, media_kinds) "
            "SELECT 'icloud', printf('p%05d', i), 'PrimarySync', '', 1600000000000 + ((i * 7919) % 3000) * 86400000 + i, "
            "  20200000 + (i * 7919) % 3000, 1700000000000 + i * 1000, i % 13 = 0, i % 97 = 0, i % 89 = 0, i % 17 = 0, "
            "  CASE WHEN i % 3 != 0 THEN (i * 31) % 170 - 85.0 END, CASE WHEN i % 3 != 0 THEN (i * 17) % 350 - 175.0 END, "
            "  (CASE WHEN i % 11 = 0 THEN 1 ELSE 0 END) | (CASE WHEN i % 7 = 0 THEN 2 ELSE 0 END) FROM n;"
            "WITH RECURSIVE n(j) AS (SELECT 0 UNION ALL SELECT j + 1 FROM n WHERE j + 1 < 40) "
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
            "  added_epoch_ms, is_favorite, is_hidden, is_deleted, has_adjustments, latitude, longitude, media_kinds) "
            "SELECT 'icloud_shared', printf('s%02d', j), 'SharedStream:s', '', 1600000000000 + j, "
            "  CASE WHEN j < 30 THEN 20200000 + j * 5 ELSE 20209999 END, 1720000000000 + j, j % 4 = 0, 0, j = 39, "
            "  j % 5 = 0, CASE WHEN j % 2 = 0 THEN 10.0 END, CASE WHEN j % 2 = 0 THEN 20.0 END, j % 3 FROM n;"
            // Half of the library's deleted photos are still in iCloud's Recently Deleted.
            "UPDATE assets SET in_recently_deleted = 1 WHERE source_id = 'icloud' AND is_deleted = 1 "
            "  AND CAST(substr(asset_id, 2) AS INTEGER) % 178 = 0;"
            "COMMIT;"));

        PageReadCounter pages;
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        struct Counts {
            QVector<QPair<int, int>> days, favoriteDays, videoDays, deletedDays;
            int all = 0, favorites = 0, videos = 0, recent = 0, edited = 0, deleted = 0, geo = 0;
            QVector<int> kinds;
            qint64 pagesRead = 0;
        };
        auto read = [&] {
            chitra::CatalogFilter favorites;
            favorites.favoritesOnly = true;
            chitra::CatalogFilter videos;
            videos.mediaKinds = chitra::MediaVideo;
            chitra::CatalogFilter recent;
            recent.addedSinceMs = 1700000000000LL + 15000 * 1000;
            chitra::CatalogFilter edited;
            edited.editedOnly = true;
            chitra::CatalogFilter deleted;
            deleted.deletedOnly = true;
            Counts c;
            pages.take();
            c.days = db.loadDayCounts({});
            c.favoriteDays = db.loadDayCounts(favorites);
            c.videoDays = db.loadDayCounts(videos);
            c.all = db.countAssetsForFilter({});
            c.favorites = db.countAssetsForFilter(favorites);
            c.videos = db.countAssetsForFilter(videos);
            c.recent = db.countAssetsForFilter(recent);
            c.edited = db.countAssetsForFilter(edited);
            c.deletedDays = db.loadDayCounts(deleted);
            c.deleted = db.countAssetsForFilter(deleted);
            c.geo = db.countGeoAssets();
            c.kinds = db.countMediaKinds();
            c.pagesRead = pages.take();
            return c;
        };
        auto compare = [](const Counts &got, const Counts &want) {
            QCOMPARE(got.days, want.days);
            QCOMPARE(got.favoriteDays, want.favoriteDays);
            QCOMPARE(got.videoDays, want.videoDays);
            QCOMPARE(got.all, want.all);
            QCOMPARE(got.favorites, want.favorites);
            QCOMPARE(got.videos, want.videos);
            QCOMPARE(got.recent, want.recent);
            QCOMPARE(got.edited, want.edited);
            QCOMPARE(got.deletedDays, want.deletedDays);
            QCOMPARE(got.deleted, want.deleted);
            QCOMPARE(got.geo, want.geo);
            QCOMPARE(got.kinds, want.kinds);
        };

        const Counts withShared = read();
        QVERIFY(execSql(dbPath, "DELETE FROM assets WHERE source_id = 'icloud_shared';"));
        const Counts sharedEmpty = read();
        QVERIFY(execSql(dbPath, "DELETE FROM sources WHERE source_id = 'icloud_shared';"));
        const Counts library = read();

        // The fixture exercises every count, and none of them includes a Shared Album photo.
        QVERIFY(library.days.size() > 1000);
        QVERIFY(library.favorites > 0 && library.videos > 0 && library.recent > 0 && library.edited > 0);
        QVERIFY(library.geo > 0 && library.kinds.value(0) > 0 && library.kinds.value(1) > 0);
        // Every 178th of 20,000, less the two of them that are hidden; the other deleted photos
        // are gone for good.
        QCOMPARE(library.deleted, 111);
        QCOMPARE(library.deletedDays.size(), 111);
        compare(withShared, library);
        compare(sharedEmpty, library);

        // Reading every library row costs tens of thousands of pages here; leaving out 40
        // Shared Album photos costs a few pages per photo per count.
        QVERIFY2(withShared.pagesRead < library.pagesRead + 4000,
                 qPrintable(QStringLiteral("library counts read %1 pages with Shared Albums, %2 without")
                                .arg(withShared.pagesRead).arg(library.pagesRead)));
    }

    // #22: every row and count follows the library switcher. Personal and Shared together are
    // exactly Both, Shared Albums belong to neither, and a file waiting to upload is personal.
    // Both's queries stay what they were; the others must not look up every photo's row to
    // learn its zone (~250 ms at 300k), so they may only read a little more than Both.
    void libraryFilterSplitsRowsAndCountsWithoutReadingEveryRow() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        {
            chitra::CatalogDb schema(dbPath);
            QVERIFY(schema.open());
            QVERIFY(!schema.hasSharedLibrary());
            QCOMPARE(schema.effectiveLibrary(chitra::Library::Shared), chitra::Library::Both);
        }
        QVERIFY(execSql(dbPath,
            "BEGIN;"
            "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
            "  ('icloud_shared', 'icloud_shared', 'Shared Albums'), ('upload', 'upload', 'Uploads');"
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < 20000) "
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
            "  added_epoch_ms, is_favorite, is_hidden, is_deleted, has_adjustments, latitude, longitude, media_kinds) "
            "SELECT 'icloud', printf('%s%05d', CASE WHEN i % 5 < 2 THEN 's' ELSE 'p' END, i), "
            "  CASE WHEN i % 5 < 2 THEN 'SharedSync-1' ELSE 'PrimarySync' END, '', "
            "  1600000000000 + ((i * 7919) % 3000) * 86400000 + i, 20200000 + (i * 7919) % 3000, "
            "  1700000000000 + i * 1000, i % 13 = 0, i % 97 = 0, i % 89 = 0, i % 17 = 0, "
            "  CASE WHEN i % 3 != 0 THEN (i * 31) % 170 - 85.0 END, CASE WHEN i % 3 != 0 THEN (i * 17) % 350 - 175.0 END, "
            "  (CASE WHEN i % 11 = 0 THEN 1 ELSE 0 END) | (CASE WHEN i % 7 = 0 THEN 2 ELSE 0 END) FROM n;"
            "INSERT INTO assets (source_id, asset_id, zone_name, local_day, capture_epoch_ms, added_epoch_ms, latitude, longitude) VALUES "
            "  ('upload', 'p-u1', '', 20290101, 1800000000000, 1800000000000, 1.0, 1.0), "
            "  ('icloud_shared', 'x1', 'SharedStream:x', 20290102, 1800000001000, 1800000001000, 2.0, 2.0);"
            "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES "
            "  ('icloud', 'A', 'PrimarySync', 'album', 'Trip'), ('icloud_shared', 'X', 'SharedStream:x', 'shared', 'Family');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) "
            "  SELECT source_id, 'A', asset_id FROM assets WHERE source_id = 'icloud' AND rowid % 51 = 0;"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud_shared', 'X', 'x1');"
            "COMMIT;"));

        PageReadCounter pages;
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        QVERIFY(db.hasSharedLibrary());
        QCOMPARE(db.effectiveLibrary(chitra::Library::Shared), chitra::Library::Shared);

        using chitra::Library;
        const auto rows = [&](chitra::CatalogFilter f, Library library, qint64 afterRowid = -1) {
            f.library = library;
            QStringList ids;
            db.streamGridAssets(f, afterRowid, [&](const chitra::GridAssetRow &row) {
                ids << QString::fromUtf8(row.assetId);
                return true;
            });
            return ids;
        };
        const auto dayTotal = [&](chitra::CatalogFilter f, Library library) {
            f.library = library;
            int n = 0;
            for (const auto &d : db.loadDayCounts(f)) {
                if (d.second <= 0)
                    return -1;
                n += d.second;
            }
            return n;
        };
        const auto count = [&](chitra::CatalogFilter f, Library library) {
            f.library = library;
            return db.countAssetsForFilter(f);
        };
        chitra::CatalogFilter all, favorites, videos, recent, edited, album, source;
        favorites.favoritesOnly = true;
        videos.mediaKinds = chitra::MediaVideo;
        recent.addedSinceMs = 1700000000000LL + 15000 * 1000;
        edited.editedOnly = true;
        album.albumSourceId = "icloud";
        album.albumId = "A";
        source.sourceId = "icloud";
        for (const chitra::CatalogFilter &f : {all, favorites, videos, recent, edited, album, source}) {
            for (const qint64 after : {qint64(-1), qint64(18000)}) {
                const QStringList both = rows(f, Library::Both, after);
                QStringList personal, shared; // Both's rows in their order, parted by id
                for (const QString &id : both)
                    (id.startsWith('s') ? shared : personal) << id;
                QVERIFY(!personal.isEmpty() && !shared.isEmpty());
                QVERIFY(!both.contains("x1"));
                QCOMPARE(rows(f, Library::Personal, after), personal);
                QCOMPARE(rows(f, Library::Shared, after), shared);
                if (after >= 0)
                    continue;
                QCOMPARE(count(f, Library::Both), int(both.size()));
                QCOMPARE(count(f, Library::Personal), int(personal.size()));
                QCOMPARE(count(f, Library::Shared), int(shared.size()));
                QCOMPARE(dayTotal(f, Library::Personal), int(personal.size()));
                QCOMPARE(dayTotal(f, Library::Shared), int(shared.size()));
            }
        }
        // A Shared Album shows all its photos whichever library is chosen.
        chitra::CatalogFilter sharedAlbum;
        sharedAlbum.albumSourceId = "icloud_shared";
        sharedAlbum.albumId = "X";
        for (const Library library : {Library::Both, Library::Personal, Library::Shared}) {
            QCOMPARE(rows(sharedAlbum, library), QStringList("x1"));
            QCOMPARE(count(sharedAlbum, library), 1);
            QCOMPARE(dayTotal(sharedAlbum, library), 1);
            int trip = -1, family = -1;
            for (const chitra::AlbumInfo &a : db.listAlbums(QString(), library))
                (a.albumId == "A" ? trip : family) = a.itemCount;
            QCOMPARE(trip, count(album, library));
            QCOMPARE(family, 1);
            QStringList geo;
            for (const chitra::GeoAsset &g : db.loadGeoAssets(library))
                geo << g.assetId;
            QCOMPARE(db.countGeoAssets(library), int(geo.size()));
            QVERIFY(!geo.contains("x1"));
            const auto inGeo = [&](const char *prefix) { return !geo.filter(QRegularExpression(QStringLiteral("^") + prefix)).isEmpty(); };
            QCOMPARE(inGeo("p"), library != Library::Shared);
            QCOMPARE(inGeo("s"), library != Library::Personal);
            QCOMPARE(db.countMediaKinds(library).value(0), count(videos, library));
        }
        qint64 newest = 0;
        const int newBoth = db.countNewSince(QString(), recent.addedSinceMs - 1);
        const int newPersonal = db.countNewSince(QString(), recent.addedSinceMs - 1, &newest, Library::Personal);
        QCOMPARE(newest, 1800000000000LL); // the upload's placeholder
        const int newShared = db.countNewSince(QString(), recent.addedSinceMs - 1, &newest, Library::Shared);
        QVERIFY(newest < 1800000000000LL && newShared > 0);
        QCOMPARE(newPersonal + newShared, newBoth);

        // What one catalog update reads.
        const auto pagesRead = [&](Library library) {
            pages.take();
            for (const chitra::CatalogFilter &f : {all, favorites, recent, edited})
                count(f, library);
            dayTotal(all, library);
            db.countGeoAssets(library);
            db.countMediaKinds(library);
            return pages.take();
        };
        const qint64 both = pagesRead(Library::Both);
        // Personal reads Both's pages plus Shared's (2.3 times Both here); without the index
        // it is 6 times, and grows with the library.
        for (const Library library : {Library::Personal, Library::Shared}) {
            const qint64 read = pagesRead(library);
            QVERIFY2(read < both * 4, qPrintable(QStringLiteral("library %1 read %2 pages, both %3")
                                                        .arg(int(library)).arg(read).arg(both)));
        }
    }

    // chitra-sync writes the catalog in transactions while the UI reads it. The image
    // loader's LRU touch for a viewer image is a write on the UI's shared connection: it
    // used to wait out sync's lock (up to 5 s) while holding that connection, so every
    // grid thumbnail queued behind it. Touches now skip instead of waiting, and the
    // background eviction pass waits only briefly.
    void imageLoadsNeverWaitForSyncWriteLock() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        QDir().mkpath(opts.cacheDir + "/thumbs");
        QDir().mkpath(opts.cacheDir + "/display");
        QVERIFY(writeTestImage(opts.cacheDir + "/thumbs/t1.jpg", QColor("#20a050"), 480, 360));
        QVERIFY(writeTestImage(opts.cacheDir + "/display/d1.jpg", QColor("#a05020"), 1600, 1200));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb schema(dbPath);
            QVERIFY(schema.open());
        }
        sqlite3 *sync = nullptr;
        QCOMPARE(sqlite3_open(dbPath.toUtf8().constData(), &sync), SQLITE_OK);
        auto closeSync = qScopeGuard([&sync] { sqlite3_close(sync); });
        QCOMPARE(sqlite3_exec(sync,
                              "INSERT INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms) "
                              "  VALUES ('icloud', 'icloud', 'iCloud Photos', '{}', 0);"
                              "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, "
                              "  original_checksum, thumb_checksum, medium_checksum, resources_json, is_deleted) "
                              "  VALUES ('icloud', 'm1', 'a.jpg', 'image', 1600, 1200, 'o1', 't1', '', '{}', 0);"
                              "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day) "
                              "  VALUES ('icloud', 'a1', 'PrimarySync', 'm1', 1780000000000, 20260528);"
                              "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                              "  VALUES ('t1', 'thumb', 'thumbs/t1.jpg', 1, 1), "
                              "         ('icloud|a1', 'display', 'display/d1.jpg', 1, 1);",
                              nullptr, nullptr, nullptr), SQLITE_OK);

        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.totalCount(), 1);
        QTRY_COMPARE(backend.thumbnailFiles(), 1); // the startup cache-limit pass has set its budget
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        // Sync holds the write lock for 1.5 s.
        QCOMPARE(sqlite3_exec(sync, "BEGIN IMMEDIATE; UPDATE assets SET added_epoch_ms = 1;", nullptr, nullptr, nullptr),
                 SQLITE_OK);
        // Each request on its own thread, as Qt's image reader thread would make it;
        // the responses move to this thread so they can be awaited and deleted here.
        auto request = [&](const QString &id, const QSize &size, QQuickImageResponse **out, double *ms) {
            QElapsedTimer t;
            t.start();
            QQuickImageResponse *r = provider->requestImageResponse(id, size);
            *ms = double(t.nsecsElapsed()) / 1e6;
            r->moveToThread(QCoreApplication::instance()->thread());
            *out = r;
        };
        QQuickImageResponse *display = nullptr, *thumb = nullptr;
        double displayMs = 0, thumbMs = 0;
        std::thread viewer(request, QStringLiteral("display/icloud%7Ca1"), QSize(2560, 2560), &display, &displayMs);
        QThread::msleep(100);
        std::thread grid(request, QStringLiteral("thumb/icloud%7Ca1"), QSize(200, 200), &thumb, &thumbMs);
        grid.join();
        QThread::msleep(1400);
        QCOMPARE(sqlite3_exec(sync, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
        viewer.join();
        std::unique_ptr<QQuickImageResponse> displayOwner(display), thumbOwner(thumb);
        QSignalSpy displayDone(display, &QQuickImageResponse::finished);
        QSignalSpy thumbDone(thumb, &QQuickImageResponse::finished);
        QVERIFY2(displayMs < 300.0 && thumbMs < 300.0,
                 qPrintable(QStringLiteral("viewer request %1 ms, grid thumbnail %2 ms").arg(displayMs).arg(thumbMs)));
        // Both images still load.
        QTRY_COMPARE(displayDone.count(), 1);
        QTRY_COMPARE(thumbDone.count(), 1);
        QVERIFY(display->errorString().isEmpty());
        QVERIFY(thumb->errorString().isEmpty());

        // The eviction pass gives up quickly while sync writes, and evicts once it can.
        QCOMPARE(sqlite3_exec(sync, "BEGIN IMMEDIATE; UPDATE assets SET added_epoch_ms = 2;", nullptr, nullptr, nullptr),
                 SQLITE_OK);
        QElapsedTimer t;
        t.start();
        backend.cacheManager()->setOriginalsBudgetBytes(0);
        QCOMPARE(backend.cacheManager()->enforceOriginalsBudget(), 0);
        QVERIFY2(t.elapsed() < 1000, qPrintable(QStringLiteral("eviction waited %1 ms").arg(t.elapsed())));
        QVERIFY(QFile::exists(opts.cacheDir + "/display/d1.jpg"));
        QCOMPARE(sqlite3_exec(sync, "COMMIT;", nullptr, nullptr, nullptr), SQLITE_OK);
        QCOMPARE(backend.cacheManager()->enforceOriginalsBudget(), 1);
        QVERIFY(!QFile::exists(opts.cacheDir + "/display/d1.jpg"));
        QVERIFY(QFile::exists(opts.cacheDir + "/thumbs/t1.jpg"));
    }

    void albumsTreeFilteringAndSharedIsolation() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            chitra::SourceInfo icloud{"icloud", "icloud", "iCloud Photos", "{}", 0, 0};
            chitra::SourceInfo shared{"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0};
            QVERIFY(db.upsertSource(icloud));
            QVERIFY(db.upsertSource(shared));

            auto makeAsset = [](const QString &sid, const QString &aid, int day, qint64 ts, bool fav) {
                chitra::LightAsset a;
                a.sourceId = sid;
                a.assetId = aid;
                a.filename = aid + ".jpg";
                a.localDay = day;
                a.captureEpochMs = ts;
                a.flags = fav ? chitra::FlagFavorite : chitra::FlagNone;
                a.width = 400;
                a.height = 300;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                makeAsset("icloud", "lib-1", 20260601, 1780272000000LL, true),
                makeAsset("icloud", "lib-2", 20260602, 1780358400000LL, false),
                makeAsset("icloud", "lib-3", 20260603, 1780444800000LL, false),
            }));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {
                makeAsset("icloud_shared", "sh-1", 20260604, 1780531200000LL, true),
                makeAsset("icloud_shared", "sh-2", 20260605, 1780617600000LL, false),
            }));

            QVERIFY(db.upsertAlbum({"icloud", "f-trips", "PrimarySync", "folder", "Trips", "", 0, true, "", 0}));
            QVERIFY(db.upsertAlbum({"icloud", "alb-kyoto", "PrimarySync", "album", "Kyoto", "f-trips", 1, true, "lib-2", 2}));
            QVERIFY(db.replaceAlbumAssets("icloud", "alb-kyoto", {"lib-2", "lib-3"}));

            QVERIFY(db.upsertAlbum({"icloud_shared", "sh-hike", "SharedStream:sh-hike", "shared", "Weekend Hike", "", 0, true, "sh-1", 2}));
            QVERIFY(db.replaceAlbumAssets("icloud_shared", "sh-hike", {"sh-1", "sh-2"}));
        }

        chitra::Backend backend(opts, new FakeFilePicker);
        QAbstractItemModelTester tester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
        QTRY_COMPARE(backend.allCount(), 3);
        QCOMPARE(backend.favoritesCount(), 1);
        QCOMPARE(backend.totalCount(), 3);

        // The album list is read beside the grid, not before the first frame.
        QTRY_COMPARE(backend.userAlbums().size(), 2);
        QCOMPARE(backend.userAlbums().at(0).toMap().value("albumId").toString(), QString("f-trips"));
        QCOMPARE(backend.userAlbums().at(0).toMap().value("depth").toInt(), 0);
        QCOMPARE(backend.userAlbums().at(1).toMap().value("albumId").toString(), QString("alb-kyoto"));
        QCOMPARE(backend.userAlbums().at(1).toMap().value("depth").toInt(), 1);
        QCOMPARE(backend.userAlbums().at(1).toMap().value("itemCount").toInt(), 2);

        QCOMPARE(backend.sharedAlbums().size(), 1);
        QCOMPARE(backend.sharedAlbums().at(0).toMap().value("albumId").toString(), QString("sh-hike"));
        QCOMPARE(backend.sharedAlbums().at(0).toMap().value("itemCount").toInt(), 2);

        backend.toggleAlbumFolder("f-trips");
        QCOMPARE(backend.userAlbums().size(), 1);
        backend.toggleAlbumFolder("f-trips");
        QCOMPARE(backend.userAlbums().size(), 2);

        backend.openAlbum("icloud", "alb-kyoto");
        QCOMPARE(backend.activeView(), QString("album"));
        QCOMPARE(backend.activeAlbumTitle(), QString("Kyoto"));
        QTRY_COMPARE(backend.totalCount(), 2);
        QCOMPARE(backend.allCount(), 3);
        QCOMPARE(backend.rowModel()->assetAt(0).value("assetId").toString(), QString("lib-3"));
        QCOMPARE(backend.rowModel()->assetAt(1).value("assetId").toString(), QString("lib-2"));

        backend.openAlbum("icloud_shared", "sh-hike");
        QCOMPARE(backend.activeAlbumTitle(), QString("Weekend Hike"));
        QTRY_COMPARE(backend.rowModel()->assetAt(0).value("sourceId").toString(), QString("icloud_shared"));
        QCOMPARE(backend.totalCount(), 2);
        QCOMPARE(backend.allCount(), 3);
    }

    // Q28: a media-type row shows exactly the library photos with that media_kinds bit,
    // newest first; hidden, deleted and Shared Album photos stay out of views and counts.
    void mediaTypeViewsFilterByKindAndCount() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            auto makeAsset = [](const QString &sid, const QString &aid, int n) {
                chitra::LightAsset a;
                a.sourceId = sid;
                a.assetId = aid;
                a.filename = aid + ".jpg";
                a.localDay = 20260600 + n;
                a.captureEpochMs = 1780272000000LL + n * 86400000LL;
                a.width = 400;
                a.height = 300;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                makeAsset("icloud", "plain", 1), makeAsset("icloud", "pano", 2), makeAsset("icloud", "live-burst", 3),
                makeAsset("icloud", "slomo", 4), makeAsset("icloud", "pano-hidden", 5),
                makeAsset("icloud", "pano-deleted", 6), makeAsset("icloud", "gif", 7),
            }));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {makeAsset("icloud_shared", "shared-pano", 8)}));
        }
        using namespace chitra;
        QVERIFY(execSql(dbPath, QByteArray(
            "UPDATE assets SET media_kinds = CASE asset_id"
            " WHEN 'pano' THEN ") + QByteArray::number(MediaPanorama)
            + " WHEN 'live-burst' THEN " + QByteArray::number(MediaLive | MediaBurst)
            + " WHEN 'slomo' THEN " + QByteArray::number(MediaVideo | MediaSlomo)
            + " WHEN 'pano-hidden' THEN " + QByteArray::number(MediaPanorama)
            + " WHEN 'pano-deleted' THEN " + QByteArray::number(MediaPanorama)
            + " WHEN 'gif' THEN " + QByteArray::number(MediaAnimated)
            + " WHEN 'shared-pano' THEN " + QByteArray::number(MediaPanorama) + " ELSE 0 END;"
            "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'pano-hidden';"
            "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'pano-deleted';"));

        Backend backend(opts, new FakeFilePicker);
        QAbstractItemModelTester tester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
        QTRY_COMPARE(backend.allCount(), 5);
        // Counts per kind, in bit order: video, live, portrait, panorama, time-lapse, slo-mo,
        // burst, screenshot, animated.
        QTRY_COMPARE(backend.mediaKindCounts(), QVariantList({1, 1, 0, 1, 0, 1, 1, 0, 1}));

        const auto shownIds = [&] {
            QStringList ids;
            for (int i = 0; i < backend.totalCount(); ++i)
                ids << backend.rowModel()->assetAt(i).value("assetId").toString();
            return ids;
        };
        backend.setView("panoramas");
        QCOMPARE(backend.activeView(), QString("panoramas"));
        QTRY_COMPARE(backend.totalCount(), 1);
        QCOMPARE(shownIds(), QStringList({"pano"}));
        QCOMPARE(backend.allCount(), 5);
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("all"));

        backend.setView("bursts");
        QTRY_COMPARE(shownIds(), QStringList({"live-burst"}));
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("view"));
        QCOMPARE(backend.backTarget().value("view").toString(), QString("panoramas"));
        backend.setView("live");
        QTRY_COMPARE(shownIds(), QStringList({"live-burst"}));
        backend.setView("slomo");
        QTRY_COMPARE(shownIds(), QStringList({"slomo"}));
        backend.setView("videos");
        QTRY_COMPARE(shownIds(), QStringList({"slomo"}));
        backend.setView("animated");
        QTRY_COMPARE(shownIds(), QStringList({"gif"}));
        backend.setView("portrait");
        QTRY_COMPARE(backend.totalCount(), 0);

        backend.goBack();
        QCOMPARE(backend.activeView(), QString("animated"));
        QTRY_COMPARE(shownIds(), QStringList({"gif"}));

        // Media types are library-wide like their counts: opened from a source, they drop
        // it rather than show that source's panoramas (here a Shared Album one) under a
        // count that excludes them. Picking a source from a media type shows its photos.
        backend.showSource("icloud_shared");
        QTRY_COMPARE(shownIds(), QStringList({"shared-pano"}));
        backend.setView("panoramas");
        QCOMPARE(backend.activeSourceId(), QString());
        QTRY_COMPARE(shownIds(), QStringList({"pano"}));
        backend.showSource("icloud_shared");
        QCOMPARE(backend.activeView(), QString("all"));
        QTRY_COMPARE(shownIds(), QStringList({"shared-pano"}));
        backend.setView("panoramas");
        QTRY_COMPARE(shownIds(), QStringList({"pano"}));

        // An unknown view still falls back to All Photos.
        backend.setView("selfies");
        QCOMPARE(backend.activeView(), QString("all"));
        QTRY_COMPARE(backend.totalCount(), 5);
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
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = script;
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = true\n"));
        const QString files = dir.filePath("files");
        QVERIFY(QDir().mkpath(files + "/Album"));
        for (const char *name : {"a.jpg", "b.jpg", "c.jpg", "notes.txt", "Album/d.jpg"})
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
        const auto indexOf = [&](const QString &assetId) {
            for (int i = 0; i < backend.totalCount(); ++i) {
                if (backend.rowModel()->assetAt(i).value("assetId").toString() == assetId)
                    return i;
            }
            return -1;
        };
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

        // Cancelling the question sends nothing.
        uploads->addPaths({files + "/Album"});
        QTRY_VERIFY(!uploads->confirmText().isEmpty());
        uploads->confirm(false);
        QVERIFY(uploads->confirmText().isEmpty());
        QCOMPARE(commands("upload").size(), 3);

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
        QTRY_COMPARE(commands("upload").size(), 4);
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

    // Q29 album targets (#237): files added to a user album show in it at once and join it in
    // A drop on New Album always asks first, with the album's name (Q29, #237): Cancel makes
    // nothing; Add creates the album in iCloud, then the files go into it, with no Undo window.
    void uploadsIntoANewAlbumAskForItsNameFirst() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = script;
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
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = script;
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

        // Only photos that can be added are shown; cancelling sends nothing.
        proposal->propose("  <b>Trip</b> ", {"P2", "HID", "P1", "P2", "DEL", "HELD", "SLIB", "SALB", "nope"}, "token", answer);
        QTRY_VERIFY(proposal->asking());
        QCOMPARE(asked.size(), 1);
        QCOMPARE(asked.first().first().toString(), QString("token"));
        QCOMPARE(proposal->title(), QString("<b>Trip</b>"));
        QCOMPARE(proposal->photos().size(), 2);
        QCOMPARE(proposal->photos().at(0).toMap().value("key").toString(), QString("icloud|P2"));
        QCOMPARE(proposal->photos().at(1).toMap().value("key").toString(), QString("icloud|P1"));
        QCOMPARE(proposal->leftOut(), 6);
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
                                         "SLIB: in the Shared Library: only photos of the Personal Library can be added",
                                         "SALB: in a Shared Album: only photos of the Personal Library can be added",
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
        QVERIFY(write(mode, "add_partly"));
        proposal->propose("Part", {"P1", "P2"}, {}, answer);
        QTRY_VERIFY(proposal->asking());
        proposal->create();
        QTRY_COMPARE(answers.size(), 9);
        QCOMPARE(outcome(), QString("created"));
        QCOMPARE(answers.last().value("reason").toString(), QString("incomplete"));
        QCOMPARE(answers.last().value("added").toInt(), 1);
        QCOMPARE(skipped(), QStringList{"P2: iCloud refused it"});
        // No translator here, so no singular.
        QCOMPARE(backend->errorMessage(), QString("Created “Part”, but 1 items couldn’t be added."));

        // iCloud refuses the album: no photos are sent.
        QVERIFY(write(mode, "create_fails"));
        proposal->propose("Gone", {"P1"}, {}, answer);
        QTRY_VERIFY(proposal->asking());
        proposal->create();
        QTRY_COMPARE(answers.size(), 10);
        QCOMPARE(outcome(), QString("failed"));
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
        QVERIFY2(said.contains("Created “Trip”, but iCloud didn’t confirm adding 2 items. Check the album before trying again."),
                 qPrintable(said.join('|')));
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
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = script;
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

        // Shared albums and folders refuse with the reason and send nothing.
        const int sent = uploadCommands().size();
        uploads->addPaths({files + "/c.jpg"}, "SH1");
        QTRY_VERIFY2(backend.errorMessage().contains("Shared albums"), qPrintable(backend.errorMessage()));
        uploads->addPaths({files + "/c.jpg"}, "FOLD");
        QTRY_VERIFY2(backend.errorMessage().contains("Folders hold albums"), qPrintable(backend.errorMessage()));
        uploads->importFiles("SH1");
        QTest::qWait(50);
        QCOMPARE(uploadCommands().size(), sent);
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
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = script;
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
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = script;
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
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = script;
        QVERIFY(writeConfig(opts, "[icloud]\nwrites = false\n"));
        QVERIFY(write(dir.filePath("a.jpg"), tinyJpeg()));

        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QVERIFY(!backend.canUpload());
        backend.uploads()->addPaths({dir.filePath("a.jpg")});
        QVERIFY2(backend.errorMessage().contains("writes = true"), qPrintable(backend.errorMessage()));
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
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true;
        opts.syncExecutable = script;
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

    // F0.4: config.toml is read at startup (after moving an old settings.ini's settings
    // into it), saved when the app changes a setting, and applied live when edited on disk,
    // including by editors that save by renaming a new file over it. A mistake warns and
    // falls back to the default without touching the file.
    // Preferences (Q31) is built from backend.settings, and saves through setSetting.
    void preferencesListTheSchemaAndSaveChanges() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(writeConfig(opts, "# mine\n[cache]\nprepare_previews = false\n"));
        chitra::Backend backend(opts, new FakeFilePicker);
        const auto setting = [&](const QString &id) {
            for (const QVariant &entry : backend.settings())
                if (entry.toMap().value("id") == id)
                    return entry.toMap();
            return QVariantMap();
        };

        QStringList ids;
        for (const QVariant &entry : backend.settings())
            ids << entry.toMap().value("id").toString();
        QStringList schemaIds;
        for (const auto &s : chitra::config::schema())
            schemaIds << s.id;
        QCOMPARE(ids, schemaIds);
        QCOMPARE(setting("cache.prepare_previews").value("value"), QVariant(false));
        QCOMPARE(setting("cache.prepare_previews").value("type"), QVariant("bool"));
        QCOMPARE(setting("cache.prepare_previews").value("live"), QVariant(false)); // read at startup
        QCOMPARE(setting("cache.limit_gb").value("live"), QVariant(true));
        QVERIFY(setting("cache.limit_gb").value("value").isNull()); // Auto

        // Back to the default removes the line; other values are added under their table.
        QSignalSpy changed(&backend, &chitra::Backend::settingsChanged);
        backend.setSetting("cache.prepare_previews", true);
        QCOMPARE(setting("cache.prepare_previews").value("value"), QVariant(true));
        QVERIFY(changed.count() >= 1);
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\n"));
        // A null value restores the default, which for previews is on, not false.
        backend.setSetting("cache.prepare_previews", false);
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\nprepare_previews = false\n"));
        backend.setSetting("cache.prepare_previews", QVariant());
        QCOMPARE(setting("cache.prepare_previews").value("value"), QVariant(true));
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\n"));
        backend.setSetting("icloud.writes", false);
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\n\n[icloud]\nwrites = false\n"));
        // The cache limit goes the way Diagnostics took it, so it applies at once.
        // What the file says, with what the app said about saving it, for a failure message.
        const auto savedState = [&] {
            return chitra::config::readText(opts.configPath) + "\n-- error: " + backend.errorMessage()
                   + "\n-- log:\n" + backend.debugLogs().join('\n');
        };
        const QString withoutLimit = "# mine\n[cache]\n\n[icloud]\nwrites = false\n";
        backend.setSetting("cache.limit_gb", 7);
        QCOMPARE(backend.cacheLimitGb(), 7);
        QCOMPARE(setting("cache.limit_gb").value("value").toDouble(), 7.0);
        // Saved first: the text after the reset is the text from before, so a wait for it
        // alone could pass before the 7 was even written.
        QTRY_VERIFY2(chitra::config::readText(opts.configPath).contains("limit_gb = 7"), qPrintable(savedState()));
        backend.setSetting("cache.limit_gb", QVariant());
        QCOMPARE(backend.cacheLimitGb(), 0);
        QTRY_VERIFY2(chitra::config::readText(opts.configPath) == withoutLimit, qPrintable(savedState()));
        backend.setSetting("cache.no_such_thing", true); // ignored

        // A setting an environment variable overrides says so, and the sheet can't change it.
        qputenv("CHITRA_ICLOUD_WRITES", "1");
        const auto unsetEnv = qScopeGuard([] { qunsetenv("CHITRA_ICLOUD_WRITES"); });
        QCOMPARE(setting("icloud.writes").value("lockedBy"), QVariant("CHITRA_ICLOUD_WRITES"));
        QCOMPARE(setting("cache.prepare_previews").value("lockedBy"), QVariant(QString()));
        backend.setSetting("icloud.writes", true);
        QTest::qWait(200);
        QVERIFY2(chitra::config::readText(opts.configPath) == withoutLimit, qPrintable(savedState()));
    }

    // #279: Preferences' reset sends a null value. It removes the setting's line even when
    // the line spells out the default (no value changes, so nothing else would), and keeps
    // the rest of the file: other settings, comments, blank lines.
    void resetRemovesALineThatHoldsTheDefault() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(writeConfig(opts, "# mine\n[cache]\nlimit_gb = 0 # Auto\nprepare_previews = true\n\n"
                                  "# writes\n[icloud]\nwrites = false\n"));
        chitra::Backend backend(opts, new FakeFilePicker);
        QCOMPARE(backend.cacheLimitGb(), 0);
        const auto state = [&] {
            return chitra::config::readText(opts.configPath) + "\n-- error: " + backend.errorMessage();
        };

        backend.setSetting("cache.prepare_previews", QVariant());
        QTRY_VERIFY2(chitra::config::readText(opts.configPath)
                         == "# mine\n[cache]\nlimit_gb = 0 # Auto\n\n# writes\n[icloud]\nwrites = false\n",
                     qPrintable(state()));
        backend.setSetting("icloud.writes", QVariant());
        QTRY_VERIFY2(chitra::config::readText(opts.configPath) == "# mine\n[cache]\nlimit_gb = 0 # Auto\n\n# writes\n[icloud]\n",
                     qPrintable(state()));
        // limit_gb = 0 is Auto already; the reset goes the cache limit's way and still
        // removes the line.
        backend.setSetting("cache.limit_gb", QVariant());
        QTRY_VERIFY2(chitra::config::readText(opts.configPath) == "# mine\n[cache]\n\n# writes\n[icloud]\n",
                     qPrintable(state()));
        QCOMPARE(backend.cacheLimitGb(), 0);
        QVERIFY2(backend.errorMessage().isEmpty(), qPrintable(backend.errorMessage()));
    }

    // #279, Q34: "Open config file" makes a missing config.toml from defaultsText(), the way a
    // save makes one (permissions, through a dotfiles symlink), and never replaces a file.
    void configCreateFileNeverReplacesOne() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        QString error;
        const QByteArray text = config::defaultsText().toUtf8();
        const auto contents = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<unreadable>");
        };

        // New, in folders that don't exist yet, with what a save gives a new file.
        const QString fresh = dir.filePath("a/chitra/config.toml");
        QCOMPARE(config::createFile(fresh, text, &error), config::Created::New);
        QCOMPARE(contents(fresh), text);
        config::Writer saver(dir.filePath("b/config.toml"), QString());
        saver.set("cache.prepare_previews", false);
        QVERIFY(saver.flush(&error));
        QCOMPARE(QFileInfo(fresh).permissions(), QFileInfo(saver.path()).permissions());
        QVERIFY(QDir(dir.filePath("a/chitra")).entryList(QDir::Files | QDir::Hidden) == QStringList{"config.toml"});

        // Anything already there stays as it is: a file with a mistake, one that can't be read.
        const QByteArray broken = "[cache\nlimit_gb = ";
        QVERIFY(write(fresh, broken));
        QCOMPARE(config::createFile(fresh, text, &error), config::Created::Existed);
        QCOMPARE(contents(fresh), broken);
        QVERIFY(QFile::setPermissions(fresh, QFileDevice::WriteOwner));
        QCOMPARE(config::createFile(fresh, text, &error), config::Created::Existed);
        QVERIFY(QFile::setPermissions(fresh, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        QCOMPARE(contents(fresh), broken);

        // A dotfiles symlink to nothing yet: its target is made, and the link stays.
        QVERIFY(QDir().mkpath(dir.filePath("dotfiles")));
        QVERIFY(QDir().mkpath(dir.filePath("c")));
        const QString link = dir.filePath("c/config.toml");
        QVERIFY(QFile::link("../dotfiles/chitra.toml", link));
        QCOMPARE(config::createFile(link, text, &error), config::Created::New);
        QVERIFY(QFileInfo(link).isSymLink());
        QCOMPARE(contents(dir.filePath("dotfiles/chitra.toml")), text);
        QCOMPARE(config::createFile(link, "other", &error), config::Created::Existed);
        QCOMPARE(contents(link), text);

        // A folder that takes no new files: an error, and nothing left behind.
        QVERIFY(QDir().mkpath(dir.filePath("locked")));
        QVERIFY(QFile::setPermissions(dir.filePath("locked"), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto unlock = qScopeGuard([&] {
            QFile::setPermissions(dir.filePath("locked"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        error.clear();
        QCOMPARE(config::createFile(dir.filePath("locked/config.toml"), text, &error), config::Created::Failed);
        QVERIFY2(error.startsWith("Couldn't create " + dir.filePath("locked/config.toml")), qPrintable(error));
        QVERIFY(QDir(dir.filePath("locked")).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot));
    }

    // #279: the Preferences button. A missing file is created from defaultsText() off the GUI
    // thread, then handed to the opener; resetting settings in it leaves defaultsText() again.
    // An existing file is opened as it is; failures are reported, never a replaced file.
    void openConfigFileCreatesAMissingOneAndOpensIt() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QList<QUrl> opened;
        bool openerWorks = true;
        opts.openUrl = [&](const QUrl &url) { opened << url; return openerWorks; };
        chitra::Backend backend(opts, new FakeFilePicker);
        QSignalSpy failed(&backend, &chitra::Backend::configFileOpenFailed);
        const QString defaults = chitra::config::defaultsText();

        QVERIFY(!QFile::exists(opts.configPath));
        backend.openConfigFile();
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(opened.first(), QUrl::fromLocalFile(opts.configPath));
        QCOMPARE(chitra::config::readText(opts.configPath), defaults);
        QCOMPARE(failed.count(), 0);
        QVERIFY(backend.debugLogs().join('\n').contains("Created " + opts.configPath));

        // Settings changed and reset in that file: back to it exactly, defaults in force.
        backend.setSetting("cache.prepare_previews", false);
        backend.setSetting("icloud.writes", false);
        backend.setSetting("cache.limit_gb", 7);
        QTRY_VERIFY(chitra::config::readText(opts.configPath).contains("limit_gb = 7"));
        QVERIFY(chitra::config::readText(opts.configPath).contains("prepare_previews = false"));
        QCOMPARE(backend.cacheLimitGb(), 7);
        for (const auto &setting : chitra::config::schema())
            backend.setSetting(setting.id, QVariant());
        QTRY_COMPARE(chitra::config::readText(opts.configPath), defaults);
        QCOMPARE(backend.cacheLimitGb(), 0);
        QVERIFY2(backend.errorMessage().isEmpty(), qPrintable(backend.errorMessage()));

        // A file with a mistake is opened as it is, to be fixed.
        const QByteArray broken = "[cache\n";
        QVERIFY(writeConfig(opts, broken));
        backend.openConfigFile();
        QTRY_COMPARE(opened.size(), 2);
        QCOMPARE(chitra::config::readText(opts.configPath), QString(broken));

        // No app takes it: the sheet is told.
        openerWorks = false;
        backend.openConfigFile();
        QTRY_COMPARE(failed.count(), 1);
        QVERIFY2(failed.last().first().toString().contains(opts.configPath), qPrintable(failed.last().first().toString()));

        // It can't be made: the sheet is told, and nothing is opened.
        QVERIFY(QFile::remove(opts.configPath));
        const QString configDir = QFileInfo(opts.configPath).absolutePath();
        QVERIFY(QFile::setPermissions(configDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto reopen = qScopeGuard([&] {
            QFile::setPermissions(configDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        openerWorks = true;
        backend.openConfigFile();
        QTRY_COMPARE(failed.count(), 2);
        QVERIFY2(failed.last().first().toString().startsWith("Couldn't create"), qPrintable(failed.last().first().toString()));
        QCOMPARE(opened.size(), 3);
        QVERIFY(!QFile::exists(opts.configPath));
    }

    // #279 review: a setting still waiting to be saved goes into the file the editor gets,
    // not after it (the editor's copy would lack it). With a dotfiles symlink to nothing,
    // the new target is watched at once, so edits in the editor apply live.
    void openConfigFileIncludesPendingSavesAndWatchesTheNewFile() {
        namespace config = chitra::config;
        {
            QTemporaryDir dir;
            config::Writer writer(dir.filePath("chitra/config.toml"), QString());
            writer.set("cache.prepare_previews", false);
            QString error;
            QCOMPARE(writer.createDefaults(&error), config::Created::New);
            QCOMPARE(config::readText(writer.path()),
                     config::withValue(config::defaultsText(), "cache.prepare_previews", false));
            QVERIFY(writer.flush(&error)); // nothing left waiting
            QCOMPARE(config::readText(writer.path()),
                     config::withValue(config::defaultsText(), "cache.prepare_previews", false));
            // A file that exists gets what is pending too, and nothing else changes.
            QVERIFY(write(writer.path(), "# mine\n"));
            writer.set("icloud.writes", false);
            QCOMPARE(writer.createDefaults(&error), config::Created::Existed);
            QCOMPARE(config::readText(writer.path()), QString("# mine\n\n[icloud]\nwrites = false\n"));
            // One with a mistake opens as it is; the value waits until it is fixed.
            QVERIFY(write(writer.path(), "[cache\n"));
            writer.set("icloud.writes", true);
            QCOMPARE(writer.createDefaults(&error), config::Created::Existed);
            QCOMPARE(config::readText(writer.path()), QString("[cache\n"));
        }

        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(QDir().mkpath(QFileInfo(opts.configPath).absolutePath()));
        QVERIFY(QDir().mkpath(dir.filePath("dotfiles")));
        QVERIFY(QFile::link(dir.filePath("dotfiles/chitra.toml"), opts.configPath));
        QList<QUrl> opened;
        opts.openUrl = [&](const QUrl &url) { opened << url; return true; };
        chitra::Backend backend(opts, new FakeFilePicker);
        backend.openConfigFile();
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(chitra::config::readText(dir.filePath("dotfiles/chitra.toml")), chitra::config::defaultsText());
        {
            QFile f(opts.configPath); // in place, through the link, as some editors save
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(f.write("[cache]\nlimit_gb = 9\n") > 0);
        }
        QTRY_COMPARE(backend.cacheLimitGb(), 9);
        // The read the button started may have seen that one; only the watch sees this.
        {
            QFile f(opts.configPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(f.write("[cache]\nlimit_gb = 11\n") > 0);
        }
        QTRY_COMPARE(backend.cacheLimitGb(), 11);

        // The target made by someone else after startup, outside the watch: opening it
        // still has it read and watched.
        QTemporaryDir other;
        auto otherOpts = backendOptions(other);
        QVERIFY(QDir().mkpath(otherOpts.dataDir));
        QVERIFY(QDir().mkpath(QFileInfo(otherOpts.configPath).absolutePath()));
        QVERIFY(QDir().mkpath(other.filePath("dotfiles")));
        QVERIFY(QFile::link(other.filePath("dotfiles/chitra.toml"), otherOpts.configPath));
        otherOpts.openUrl = opts.openUrl;
        chitra::Backend later(otherOpts, new FakeFilePicker);
        QVERIFY(write(other.filePath("dotfiles/chitra.toml"), "[cache]\nlimit_gb = 5\n"));
        later.openConfigFile();
        QTRY_COMPARE(opened.size(), 2);
        QTRY_COMPARE(later.cacheLimitGb(), 5);
        QVERIFY(write(other.filePath("dotfiles/chitra.toml"), "[cache]\nlimit_gb = 6\n"));
        QTRY_COMPARE(later.cacheLimitGb(), 6);
    }

    void configAppliesLiveAndSavesFromTheApp() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true; // online, as the app runs
        opts.syncExecutable = script;
        const QByteArray savedOffline = qgetenv("CHITRA_OFFLINE"); // the QA runner sets it
        qunsetenv("CHITRA_OFFLINE");
        const auto restoreOffline = qScopeGuard([&] {
            if (!savedOffline.isNull())
                qputenv("CHITRA_OFFLINE", savedOffline);
        });
        QVERIFY(writeConfig(opts, "# mine\n[cache]\nlimit_gb = 3\n"));
        {
            QSettings ini(QDir(opts.dataDir).filePath("settings.ini"), QSettings::IniFormat);
            ini.setValue("icloud/writes", false); // from before config.toml
            ini.setValue("ui/heatmap_pinned", false);
        }
        const auto replaceConfig = [&](const QByteArray &toml) { // write a new file, rename it over
            QFile tmp(opts.configPath + ".new");
            return tmp.open(QIODevice::WriteOnly) && tmp.write(toml) == toml.size() && (tmp.close(), true)
                && ::rename(QFile::encodeName(tmp.fileName()).constData(), QFile::encodeName(opts.configPath).constData()) == 0;
        };

        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        const auto writesInForce = [&] {
            for (const QVariant &entry : backend.settings())
                if (entry.toMap().value("id") == "icloud.writes")
                    return entry.toMap().value("value");
            return QVariant();
        };
        QCOMPARE(writesInForce(), QVariant(false)); // icloud.writes came across from settings.ini
        QCOMPARE(backend.cacheLimitGb(), 3);
        QVERIFY(!backend.heatmapPinned()); // state stays in settings.ini
        QCOMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\nlimit_gb = 3\n\n[icloud]\nwrites = false\n"));

        // A change made in the app is saved in place, keeping what the user wrote.
        backend.setCacheLimitGb(4);
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\nlimit_gb = 4\n\n[icloud]\nwrites = false\n"));

        // An edit on disk applies without a restart and isn't written back.
        const QByteArray edited = "[cache]\nlimit_gb = 5 # bigger\n[icloud]\nwrites = true\n";
        QSignalSpy cacheChanged(&backend, &chitra::Backend::cacheChanged);
        QVERIFY(replaceConfig(edited));
        QTRY_COMPARE(backend.cacheLimitGb(), 5);
        QVERIFY(cacheChanged.count() >= 1);
        QTest::qWait(300);
        QCOMPARE(chitra::config::readText(opts.configPath), QString(edited));
        QVERIFY(backend.noticeMessage().isEmpty());

        // A second edit to the same, re-watched file applies too.
        QVERIFY(writeConfig(opts, "[cache]\nlimit_gb = 6\n"));
        QTRY_COMPARE(backend.cacheLimitGb(), 6);

        // A file that turns unreadable keeps the settings in force, with a warning.
        QVERIFY(QFile::setPermissions(opts.configPath, QFileDevice::WriteOwner));
        QTRY_VERIFY(backend.debugLogs().join('\n').contains("Couldn't read"));
        QCOMPARE(backend.cacheLimitGb(), 6);
        QVERIFY(QFile::setPermissions(opts.configPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner));

        // A syntax error keeps the settings in force too, with a warning naming the line.
        QVERIFY(writeConfig(opts, "[cache]\nlimit_gb = six\n"));
        QTRY_VERIFY(backend.debugLogs().join('\n').contains("config.toml line 2: Error"));
        QCOMPARE(backend.cacheLimitGb(), 6);

        // A mistake: a warning naming the line, the default for that setting, the file as is.
        const QByteArray broken = "[cache]\nlimit_gb = \"six\"\n";
        QVERIFY(writeConfig(opts, broken));
        QTRY_COMPARE(backend.cacheLimitGb(), 0); // Auto
        QTRY_VERIFY2(backend.noticeMessage().contains("config.toml"), qPrintable(backend.noticeMessage()));
        QVERIFY(backend.debugLogs().join('\n').contains("config.toml line 2: cache.limit_gb"));
        QCOMPARE(chitra::config::readText(opts.configPath), QString(broken));

        // A warning that arrives while an error is up is logged, and the error stays to be read.
        const QString configDir = QFileInfo(opts.configPath).absolutePath();
        QVERIFY(QFile::setPermissions(configDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto reopen = qScopeGuard([&] {
            QFile::setPermissions(configDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        backend.setCacheLimitGb(9);
        QTRY_VERIFY2(backend.errorMessage().contains("Couldn't save"), qPrintable(backend.errorMessage()));
        QVERIFY(backend.debugLogs().join('\n').contains("Couldn't save " + opts.configPath)); // the details
        const QString saveError = backend.errorMessage();
        {
            QFile f(opts.configPath); // in place: the folder takes no new files now
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(f.write("[cache]\nprepare_previews = 3\n") > 0);
        }
        QTRY_VERIFY(backend.debugLogs().join('\n').contains("config.toml line 2: cache.prepare_previews"));
        QCOMPARE(backend.errorMessage(), saveError);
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

    // A viewer or slideshow image is the photo or nothing (#325 review): a video waiting to
    // upload, a queued file that is gone or unreadable, and a photo no longer in the catalog
    // fail at the display tier, so a slideshow skips them instead of showing a gray square.
    // Grid tiles keep their placeholder.
    void displayImagesFailRatherThanShowAPlaceholder() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(write(dir.filePath("broken.png"), "not an image"));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
        }
        QVERIFY(execSql(dbPath, ("INSERT INTO sources (source_id, kind, label) VALUES ('upload', 'upload', 'Uploads');"
                                 "INSERT INTO upload_queue (upload_id, path, state, created_ms) VALUES"
                                 " (1, '" + dir.filePath("gone.png") + "', 'queued', 1),"
                                 " (2, '" + dir.filePath("broken.png") + "', 'queued', 1),"
                                 " (3, '" + dir.filePath("clip.mov") + "', 'queued', 1);"
                                 "INSERT INTO masters (source_id, master_id, filename, item_type) VALUES"
                                 " ('upload', 'u1', 'gone.png', 'image'), ('upload', 'u2', 'broken.png', 'image'),"
                                 " ('upload', 'u3', 'clip.mov', 'video');"
                                 "INSERT INTO assets (source_id, asset_id, master_id, local_day) VALUES"
                                 " ('upload', 'u1', 'u1', 20250912), ('upload', 'u2', 'u2', 20250912),"
                                 " ('upload', 'u3', 'u3', 20250912);").toUtf8()));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        for (const char *id : {"upload%7Cu1", "upload%7Cu2", "upload%7Cu3", "icloud%7Cnever-synced"}) {
            auto display = requestImage(provider.get(), QStringLiteral("display/%1?r=0").arg(id), QSize(64, 64));
            QVERIFY2(!display->errorString().isEmpty(), id);
            QVERIFY2(!display->textureFactory(), id);
            auto thumb = requestImage(provider.get(), QStringLiteral("thumb/%1?r=0").arg(id), QSize(64, 64));
            const std::unique_ptr<QQuickTextureFactory> tile(thumb->textureFactory()); // the caller's to delete
            QVERIFY2(thumb->errorString().isEmpty() && tile, id);
        }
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

    // Recently Deleted (#24): the deleted photos iCloud still holds, and no others; days
    // remaining only from a date that makes sense; nothing in it can be changed.
    // Recently Deleted follows Both / Personal / Shared like the other views, count included (#22).
    void recentlyDeletedFollowsTheLibraryChoice() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (const char *id : {"mine", "mine-deleted-1", "mine-deleted-2", "ours", "ours-deleted"}) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = id;
                a.filename = a.assetId + ".jpg";
                a.localDay = 20200101 + int(assets.size());
                a.captureEpochMs = 1577836800000LL + assets.size() * 86400000LL;
                a.width = 400;
                a.height = 300;
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
        }
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET zone_name = 'SharedSync-0000' WHERE asset_id LIKE 'ours%';"
            "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1 WHERE asset_id LIKE '%deleted%';"));

        chitra::Backend backend(opts, new FakeFilePicker);
        const auto shownIds = [&] {
            QStringList ids;
            for (int i = 0; i < backend.totalCount(); ++i)
                ids << backend.rowModel()->assetAt(i).value("assetId").toString();
            return ids;
        };
        QTRY_COMPARE(backend.allCount(), 2);
        QCOMPARE(backend.deletedCount(), 3);
        backend.setView("deleted");
        QTRY_COMPARE(shownIds(), QStringList({"ours-deleted", "mine-deleted-2", "mine-deleted-1"}));

        backend.setLibrary("shared");
        QTRY_COMPARE(shownIds(), QStringList({"ours-deleted"}));
        QCOMPARE(backend.deletedCount(), 1);
        backend.setLibrary("personal");
        QTRY_COMPARE(shownIds(), QStringList({"mine-deleted-2", "mine-deleted-1"}));
        QCOMPARE(backend.deletedCount(), 2);
        backend.setLibrary("both");
        QTRY_COMPARE(backend.deletedCount(), 3);
        QCOMPARE(shownIds().size(), 3);
    }

    void recentlyDeletedView() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            auto makeAsset = [](const QString &sid, const QString &aid, int n) {
                chitra::LightAsset a;
                a.sourceId = sid;
                a.assetId = aid;
                a.filename = aid + ".jpg";
                a.localDay = 20200100 + n;
                a.captureEpochMs = 1577836800000LL + n * 86400000LL; // January 2020
                a.width = 400;
                a.height = 300;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                makeAsset("icloud", "live", 1), makeAsset("icloud", "gone-for-good", 2),
                makeAsset("icloud", "deleted-12-days", 3), makeAsset("icloud", "deleted-no-date", 4),
                makeAsset("icloud", "deleted-date-past", 5), makeAsset("icloud", "deleted-date-far", 6),
                makeAsset("icloud", "deleted-hidden", 7), makeAsset("icloud", "deleted-tomorrow", 8),
                makeAsset("icloud", "deleted-40-days", 9),
            }));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {makeAsset("icloud_shared", "shared", 10)}));
        }
        QDate today(2026, 6, 15);
        opts.today = [&today] { return today; };
        const auto at = [&](int days) {
            return QByteArray::number(QDateTime(today.addDays(days), QTime(9, 30)).toMSecsSinceEpoch());
        };
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET is_deleted = 1 WHERE asset_id LIKE 'deleted-%' OR asset_id = 'gone-for-good';"
            "UPDATE assets SET in_recently_deleted = 1 WHERE asset_id LIKE 'deleted-%';"
            // Hidden photos are in no view yet, deleted or not.
            "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'deleted-hidden';"
            // A date on a photo iCloud no longer lists must not bring it back.
            "UPDATE assets SET expunge_epoch_ms = " + at(12) + " WHERE asset_id IN ('deleted-12-days', 'gone-for-good');"
            "UPDATE assets SET expunge_epoch_ms = " + at(-18) + " WHERE asset_id = 'deleted-date-past';"
            "UPDATE assets SET expunge_epoch_ms = " + at(41) + " WHERE asset_id = 'deleted-date-far';"
            "UPDATE assets SET expunge_epoch_ms = " + at(1) + " WHERE asset_id = 'deleted-tomorrow';"
            "UPDATE assets SET expunge_epoch_ms = " + at(40) + " WHERE asset_id = 'deleted-40-days';"));

        const QStringList before = {"deleted-40-days", "deleted-tomorrow", "deleted-date-far",
                                    "deleted-date-past", "deleted-no-date", "deleted-12-days"};
        {
            chitra::Backend backend(opts, new FakeFilePicker);
            QAbstractItemModelTester tester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
            QTRY_COMPARE(backend.allCount(), 1);
            QCOMPARE(backend.deletedCount(), 6);
            // The date is read with the view only: nothing is held for it elsewhere.
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-12-days"), -1);

            const auto shownIds = [&] {
                QStringList ids;
                for (int i = 0; i < backend.totalCount(); ++i)
                    ids << backend.rowModel()->assetAt(i).value("assetId").toString();
                return ids;
            };
            backend.showSource("icloud_shared");
            backend.setView("deleted");
            QCOMPARE(backend.activeView(), QString("deleted"));
            QCOMPARE(backend.activeSourceId(), QString()); // spans the library, like its count
            // Capture order, newest first; a hidden photo that was deleted is listed too.
            QTRY_COMPARE(shownIds(), before);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-12-days"), 12);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-tomorrow"), 1);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-40-days"), 40);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-no-date"), -1);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-date-past"), -1); // not a removal time, whatever it is
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-date-far"), -1);  // longer than iCloud keeps anything
            QCOMPARE(backend.deletedDaysLeft("icloud|gone-for-good"), -1);
            QCOMPARE(backend.deletedDaysLeft("icloud|live"), -1);
            // The number follows the calendar, and the badges hear of a new day when the
            // owner comes back, though nothing in the catalog changed.
            QSignalSpy updated(&backend, &chitra::Backend::catalogUpdated);
            backend.onWindowActivated();
            QCOMPARE(updated.count(), 0);
            today = today.addDays(11);
            backend.onWindowActivated();
            QCOMPARE(updated.count(), 1);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-12-days"), 1);
            today = today.addDays(1);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-12-days"), -1);
            today = QDate(2026, 6, 15);
            backend.setView("all");
            QTRY_COMPARE(shownIds(), QStringList({"live"}));
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-12-days"), -1);
        }

        // A sync moves photos in and out of the view without a new rowid, and here without
        // changing the count: one restored, one removed for good, one deleted, one listed
        // again. The cheap update after a sync batch (no verify asked) must still show it.
        chitra::CatalogLoader loader(dbPath);
        QVector<chitra::CatalogLoader::Message> messages;
        loader.setHandler([&](chitra::CatalogLoader::Message &&m) { messages.push_back(std::move(m)); });
        chitra::CatalogFilter deleted;
        deleted.deletedOnly = true;
        const auto ids = [](const chitra::SnapshotPtr &snap) {
            QStringList out;
            for (int i = 0; i < snap->size(); ++i)
                out << snap->photo(i).assetId();
            return out;
        };
        loader.startFullLoad(1, deleted, 0, 0);
        QVERIFY(loader.waitAndDeliver(10000));
        const chitra::SnapshotPtr base = messages.first().snapshot;
        QTRY_VERIFY(std::any_of(messages.cbegin(), messages.cend(), [](const auto &m) {
            return m.kind == chitra::CatalogLoader::Message::Kind::LoadDone;
        }));
        QCOMPARE(ids(base), before);
        QCOMPARE(messages.first().counts.deletedExpiry.size(), 5);
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET is_deleted = 0, in_recently_deleted = 0, expunge_epoch_ms = 0 WHERE asset_id = 'deleted-12-days';"
            "UPDATE assets SET in_recently_deleted = 0 WHERE asset_id = 'deleted-no-date';"
            "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1, expunge_epoch_ms = " + at(30) + " WHERE asset_id = 'live';"
            "UPDATE assets SET in_recently_deleted = 1 WHERE asset_id = 'gone-for-good';"));
        messages.clear();
        loader.startUpdate(1, deleted, 0, 0, base, false);
        QVERIFY(loader.waitAndDeliver(10000));
        QVERIFY(messages.first().changed);
        QCOMPARE(ids(messages.first().snapshot), QStringList({"deleted-40-days", "deleted-tomorrow",
                                                             "deleted-date-far", "deleted-date-past", "gone-for-good", "live"}));
        QCOMPARE(messages.first().counts.deleted, 6);
        QCOMPARE(messages.first().counts.all, 1);
        QCOMPARE(messages.first().counts.deletedExpiry.value("icloud|live"), at(30).toLongLong());
        QVERIFY(!messages.first().counts.deletedExpiry.contains("icloud|deleted-12-days"));
        // Other views read no dates at all.
        messages.clear();
        loader.startFullLoad(2, chitra::CatalogFilter(), 0, 0);
        QVERIFY(loader.waitAndDeliver(10000));
        QCOMPARE(messages.first().counts.deleted, 6);
        QVERIFY(messages.first().counts.deletedExpiry.isEmpty());
    }

    void recentlyAddedAndEditedViews() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            auto makeAsset = [](const QString &sid, const QString &aid, int n) {
                chitra::LightAsset a;
                a.sourceId = sid;
                a.assetId = aid;
                a.filename = aid + ".jpg";
                a.localDay = 20200100 + n;
                a.captureEpochMs = 1577836800000LL + n * 86400000LL; // January 2020
                a.width = 400;
                a.height = 300;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                makeAsset("icloud", "old-scan-added-today", 1), makeAsset("icloud", "added-at-cutoff", 2),
                makeAsset("icloud", "added-before-cutoff", 3), makeAsset("icloud", "edited-long-ago", 4),
                makeAsset("icloud", "recent-hidden", 5), makeAsset("icloud", "edited-deleted", 6),
            }));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {makeAsset("icloud_shared", "shared-recent-edited", 7)}));
        }
        // A fixed "today", and the 30-day cutoff worked out by hand rather than by the
        // helper the filter uses, so a change to the window fails here.
        QDate today(2026, 6, 15);
        opts.today = [&today] { return today; };
        const qint64 cutoff = QDateTime(QDate(2026, 5, 16), QTime(0, 0)).toMSecsSinceEpoch();
        const qint64 now = QDateTime(today, QTime(12, 0)).toMSecsSinceEpoch();
        const auto ms = [](qint64 v) { return QByteArray::number(v); };
        QVERIFY(execSql(dbPath, "UPDATE assets SET added_epoch_ms = " + ms(cutoff - 86400000LL) + ";"
                                "UPDATE assets SET added_epoch_ms = " + ms(now) + " WHERE asset_id IN "
                                "('old-scan-added-today', 'recent-hidden', 'shared-recent-edited');"
                                "UPDATE assets SET added_epoch_ms = " + ms(cutoff) + " WHERE asset_id = 'added-at-cutoff';"
                                "UPDATE assets SET added_epoch_ms = " + ms(cutoff - 1) + " WHERE asset_id = 'added-before-cutoff';"
                                "UPDATE assets SET has_adjustments = 1 WHERE asset_id IN "
                                "('edited-long-ago', 'edited-deleted', 'shared-recent-edited');"
                                "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'recent-hidden';"
                                "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'edited-deleted';"));

        chitra::Backend backend(opts, new FakeFilePicker);
        QAbstractItemModelTester tester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
        QTRY_COMPARE(backend.allCount(), 4);
        QCOMPARE(backend.recentCount(), 2);
        QCOMPARE(backend.editedCount(), 1);

        const auto shownIds = [&] {
            QStringList ids;
            for (int i = 0; i < backend.totalCount(); ++i)
                ids << backend.rowModel()->assetAt(i).value("assetId").toString();
            return ids;
        };
        backend.setView("recent");
        QCOMPARE(backend.activeView(), QString("recent"));
        // Capture order, newest first: an old photo added today sits under its old date.
        QTRY_COMPARE(shownIds(), QStringList({"added-at-cutoff", "old-scan-added-today"}));
        backend.setView("edited");
        QTRY_COMPARE(shownIds(), QStringList({"edited-long-ago"}));
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("view"));
        QCOMPARE(backend.backTarget().value("view").toString(), QString("recent"));
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("recent"));
        QTRY_COMPARE(backend.totalCount(), 2);

        // Both views span the library, like their counts: opened from Shared Albums they
        // drop the source instead of showing its photos.
        backend.showSource("icloud_shared");
        QTRY_COMPARE(shownIds(), QStringList({"shared-recent-edited"}));
        backend.setView("recent");
        QCOMPARE(backend.activeSourceId(), QString());
        QTRY_COMPARE(shownIds(), QStringList({"added-at-cutoff", "old-scan-added-today"}));
        backend.showSource("icloud_shared");
        backend.setView("edited");
        QCOMPARE(backend.activeSourceId(), QString());
        QTRY_COMPARE(shownIds(), QStringList({"edited-long-ago"}));

        // Left open past midnight: coming back to the window moves the window on a day.
        backend.setView("recent");
        QTRY_COMPARE(backend.totalCount(), 2);
        today = today.addDays(1);
        backend.onWindowActivated();
        QTRY_COMPARE(shownIds(), QStringList({"old-scan-added-today"}));
        QTRY_COMPARE(backend.recentCount(), 1);
        // Elsewhere only the count moves, on R as well. One photo falls out of the moved
        // window and one stays in it: 2 only if R recounted with the new cutoff (no
        // recount leaves 1, a recount with the old cutoff gives 3).
        backend.setView("all");
        QTRY_COMPARE(backend.totalCount(), 4);
        const auto at = [&](int day) { return ms(QDateTime(QDate(2026, 5, day), QTime(1, 0)).toMSecsSinceEpoch()); };
        QVERIFY(execSql(dbPath, "UPDATE assets SET added_epoch_ms = " + at(17) + " WHERE asset_id = 'added-before-cutoff';"
                                "UPDATE assets SET added_epoch_ms = " + at(18) + " WHERE asset_id = 'edited-long-ago';"));
        today = today.addDays(1);
        backend.refreshNow();
        QTRY_COMPARE(backend.recentCount(), 2);
    }

    void mapZoomOutStopsAtOneWorldAndStillPans() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(2560, 1200, 1);
        const auto coversWidth = [&] {
            return 256.0 * std::pow(2.0, map.zoom()) >= map.viewportWidth() - 0.001;
        };
        map.zoomAt(-100, 1280, 600);
        QVERIFY(coversWidth());
        const double before = map.centerLon();
        map.panByPixels(640, 0);
        QVERIFY(std::abs(map.centerLon() - before) > 1);
        map.panByPixels(2560, 0);
        QVERIFY(std::abs(map.centerLon() - chitra::MapController::wrapLon(before - 90)) < 0.001);
        map.setCenterAndZoom(0, 0, 1.5);
        QVERIFY(coversWidth());
        map.fitAllPhotos();
        QVERIFY(coversWidth());
        map.setViewportWidth(3200);
        QVERIFY(coversWidth());
        map.setDisplayMetrics(3840, 1600, 2);
        QVERIFY(coversWidth());
        map.zoomOut();
        QVERIFY(coversWidth());
    }

    void mapVerticalBoundsFollowViewportThroughPanZoomAndResize() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(1024, 600, 1);
        const auto worldCoversViewport = [&] {
            const double worldPx = 256.0 * std::pow(2.0, map.zoom());
            const double centerY = chitra::MapController::latToWorldY(map.centerLat()) * worldPx;
            return centerY - map.viewportHeight() / 2 >= -0.001
                && centerY + map.viewportHeight() / 2 <= worldPx + 0.001;
        };
        map.setCenterAndZoom(0, 0, 2);
        for (const double direction : {-1.0, 1.0}) {
            map.panByPixels(0, direction * 100000);
            QVERIFY(worldCoversViewport());
            const double edge = map.centerLat();
            map.panByPixels(0, direction * 100000);
            QCOMPARE(map.centerLat(), edge);
            map.zoomAt(-10, 400, 30);
            QVERIFY(worldCoversViewport());
            map.setCenterAndZoom(direction * 85, 0, 3);
            QVERIFY(worldCoversViewport());
        }
        // Portrait windows must fit vertically too, leaving no draggable blank bands.
        map.setDisplayMetrics(400, 1600, 2);
        map.zoomAt(-100, 200, 800);
        QVERIFY(worldCoversViewport());
        map.panByPixels(200, 100000);
        QVERIFY(worldCoversViewport());
        QVERIFY(std::abs(map.centerLat()) < 1e-8);
        QVERIFY(std::abs(map.centerLon()) > 1);
        map.setViewportHeight(2400);
        QVERIFY(worldCoversViewport());
        map.setDisplayMetrics(2560, 1200, 1);
        map.fitAllPhotos();
        QVERIFY(worldCoversViewport());
    }

    void mapZoomKeepsOutgoingTilesUntilReplacementIsReady() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(900, 600, 1);
        map.setCenterAndZoom(0, 0, 4.2);
        auto *model = qobject_cast<QAbstractItemModel *>(map.tileModel());
        QAbstractItemModelTester tester(model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        const auto countAtZoom = [&](int z) {
            int count = 0;
            for (int row = 0; row < model->rowCount(); ++row)
                count += model->data(model->index(row, 0), chitra::MapTileModel::ZRole).toInt() == z;
            return count;
        };
        // Initial positioning is not a zoom transition to preserve.
        QMetaObject::invokeMethod(&map, "finishTileTransition", Q_ARG(int, 4));
        const int previousCount = countAtZoom(4);
        map.zoomAt(0.4, 450, 300); // nearest tile level changes from 4 to 5
        QCOMPARE(countAtZoom(4), previousCount);
        QVERIFY(countAtZoom(5) > 0);
        map.zoomAt(1, 450, 300); // rapid input retains just the original fallback
        QCOMPARE(countAtZoom(4), previousCount);
        QCOMPARE(countAtZoom(5), 0);
        QVERIFY(countAtZoom(6) > 0);
        QVERIFY(QMetaObject::invokeMethod(&map, "finishTileTransition", Q_ARG(int, 5)));
        QCOMPARE(countAtZoom(4), previousCount); // stale completion cannot clear it
        QVERIFY(QMetaObject::invokeMethod(&map, "finishTileTransition", Q_ARG(int, 6)));
        QCOMPARE(countAtZoom(4), 0);
        map.clear();
        QCOMPARE(model->rowCount(), 0);
    }

    void mapRetainedTilesKeepDistinctWorldCopies() {
        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setDisplayMetrics(1024, 600, 1);
        map.setCenterAndZoom(0, 22, 2.51);
        map.finishTileTransition(3);
        map.zoomOut();
        auto *model = qobject_cast<QAbstractItemModel *>(map.tileModel());
        bool covered = false;
        for (int row = 0; row < model->rowCount(); ++row) {
            const auto i = model->index(row, 0);
            if (!model->data(i, chitra::MapTileModel::RetainedRole).toBool())
                continue;
            const double x = model->data(i, chitra::MapTileModel::ScreenXRole).toDouble();
            const double y = model->data(i, chitra::MapTileModel::ScreenYRole).toDouble();
            const double size = model->data(i, chitra::MapTileModel::TileSizeRole).toDouble();
            covered |= QRectF(x, y, size, size).contains(QPointF(1023, 300));
        }
        QVERIFY(covered);
    }

    void mapControllerProjectionClusteringZoomAndTileCache() {
        const double lat = 37.7749;
        const double lon = -122.4194;
        const double wx = chitra::MapController::lonToWorldX(lon);
        const double wy = chitra::MapController::latToWorldY(lat);
        QVERIFY(std::abs(chitra::MapController::worldXToLon(wx) - lon) < 1e-6);
        QVERIFY(std::abs(chitra::MapController::worldYToLat(wy) - lat) < 1e-6);

        QTemporaryDir dir;
        chitra::MapController map(dir.filePath("catalog.db"), nullptr);
        map.setViewportWidth(900);
        map.setViewportHeight(600);

        QVector<chitra::GeoAsset> pts = {
            {"icloud", "sf-1", "SF1.JPG", "", 1780500000000LL, 37.7749, -122.4194, chitra::FlagNone},
            {"icloud", "sf-2", "SF2.JPG", "", 1780400000000LL, 37.7751, -122.4190, chitra::FlagNone},
            {"icloud", "sf-3", "SF3.JPG", "", 1780300000000LL, 37.8024, -122.4058, chitra::FlagNone},
            {"icloud", "tokyo-1", "TK1.JPG", "", 1780200000000LL, 35.6762, 139.6503, chitra::FlagNone},
        };
        map.setGeoAssetsForTest(pts, /*autoFit=*/false);
        map.setCenterAndZoom(36.0, -170.0, 2.0);
        QCOMPARE(map.totalGeoCount(), 4);

        QCOMPARE(map.clusters().size(), 2);
        int sfClusterIdx = -1;
        int tokyoClusterIdx = -1;
        for (int i = 0; i < map.clusters().size(); ++i) {
            const QVariantMap c = map.clusters().at(i).toMap();
            if (c.value("count").toInt() == 3) {
                sfClusterIdx = i;
                QCOMPARE(c.value("coverKey").toString(), QString("icloud|sf-1"));
            } else if (c.value("count").toInt() == 1) {
                tokyoClusterIdx = i;
                QCOMPARE(c.value("coverKey").toString(), QString("icloud|tokyo-1"));
            }
        }
        QVERIFY(sfClusterIdx >= 0);
        QVERIFY(tokyoClusterIdx >= 0);

        QSignalSpy viewerSpy(&map, &chitra::MapController::openViewerRequested);
        map.activateCluster(tokyoClusterIdx);
        QCOMPARE(viewerSpy.count(), 1);
        QCOMPARE(viewerSpy.first().at(0).toStringList(), QStringList{"icloud|tokyo-1"});

        const double zoomBefore = map.zoom();
        map.activateCluster(sfClusterIdx);
        QVERIFY(map.zoom() > zoomBefore + 5.0);
        QVERIFY(map.drawerOpen());
        QCOMPARE(map.drawerPhotos().size(), 3);
        QCOMPARE(map.clusters().size(), 2);

        viewerSpy.clear();
        map.openDrawerPhoto(1);
        QCOMPARE(viewerSpy.count(), 1);
        QCOMPARE(viewerSpy.first().at(0).toStringList(), QStringList({"icloud|sf-1", "icloud|sf-2", "icloud|sf-3"}));
        QCOMPARE(viewerSpy.first().at(1).toInt(), 1);

        // Zoom clamps at the offline basemap ceiling.
        map.setCenterAndZoom(37.7749, -122.4194, 18.0);
        QCOMPARE(map.zoom(), chitra::MapController::kMaxZoom);

        // MapTileProvider renders the bundled offline basemap asynchronously and caches in RAM.
        chitra::MapTileProvider tileProv;
        std::unique_ptr<QQuickImageResponse> baseResp(tileProv.requestImageResponse("dark/2/1/1", QSize(384, 384)));
        QSignalSpy baseDone(baseResp.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(baseDone.count(), 1);
        std::unique_ptr<QQuickTextureFactory> baseTex(baseResp->textureFactory());
        QVERIFY(baseTex != nullptr);
        const QImage baseImg = baseTex->image();
        QCOMPARE(baseImg.width(), 384);
        QCOMPARE(baseImg.height(), 384);

        // Second request for the same tile hits the in-memory cache and returns identical pixels.
        std::unique_ptr<QQuickImageResponse> cachedResp(tileProv.requestImageResponse("dark/2/1/1", QSize(384, 384)));
        QSignalSpy cachedDone(cachedResp.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(cachedDone.count(), 1);
        std::unique_ptr<QQuickTextureFactory> cachedTex(cachedResp->textureFactory());
        QVERIFY(cachedTex != nullptr);
        QCOMPARE(cachedTex->image(), baseImg);

        // Verify DPR-aware tile snapping across laptop/desktop resolutions.
        QCOMPARE(chitra::MapTileProvider::snapTilePixels(QSize(256, 256)), 256);
        QCOMPARE(chitra::MapTileProvider::snapTilePixels(QSize(384, 384)), 384);
        QCOMPARE(chitra::MapTileProvider::snapTilePixels(QSize(512, 512)), 512);
        QCOMPARE(chitra::MapTileProvider::snapTilePixels(QSize(768, 768)), 768);
        QCOMPARE(chitra::MapTileProvider::snapTilePixels(QSize(1024, 1024)), 1024);

        // Verify MapTileModel and MapLabelModel uphold Qt model contracts across pan/zoom/clear.
        map.setTileProvider(&tileProv);
        QAbstractItemModelTester tileModelTester(qobject_cast<QAbstractItemModel *>(map.tileModel()),
                                                 QAbstractItemModelTester::FailureReportingMode::Fatal);
        QAbstractItemModelTester labelModelTester(qobject_cast<QAbstractItemModel *>(map.labelModel()),
                                                  QAbstractItemModelTester::FailureReportingMode::Fatal);
        map.setCenterAndZoom(37.7749, -122.4194, 4.2);
        map.panByPixels(60.0, -40.0);
        map.zoomIn();
        QVERIFY(qobject_cast<QAbstractItemModel *>(map.tileModel())->rowCount() > 0);
        QVERIFY(qobject_cast<QAbstractItemModel *>(map.labelModel())->rowCount() > 0);
        map.setTileProvider(nullptr);

        std::unique_ptr<QQuickImageResponse> cancelResp(tileProv.requestImageResponse("light/2/0/0", QSize(256, 256)));
        cancelResp->cancel();
        QTest::qWait(50);
    }

    void offlineBasemapRenderingAndCorruptionResilience() {
        const QString basemapPath = chitra::Basemap::findBasemapFile();
        QVERIFY2(!basemapPath.isEmpty() && QFileInfo::exists(basemapPath),
                 "Bundled share/basemap/world.cbm must be discoverable");

        chitra::Basemap bm(basemapPath);
        QVERIFY(!bm.isValid()); // Lazy: not loaded until first render

        auto hasColorNear = [](const QImage &img, const QColor &target, int tol = 10) {
            for (int y = 0; y < img.height(); y += 2) {
                for (int x = 0; x < img.width(); x += 2) {
                    const QColor c = img.pixelColor(x, y);
                    if (std::abs(c.red() - target.red()) <= tol
                        && std::abs(c.green() - target.green()) <= tol
                        && std::abs(c.blue() - target.blue()) <= tol) {
                        return true;
                    }
                }
            }
            return false;
        };

        // 1. Dark and light ocean tile (South Pacific: z=4, x=1, y=10) renders bathymetry ocean
        const QImage darkOcean = bm.renderTile("dark", 4, 1, 10, 256);
        const QImage lightOcean = bm.renderTile("light", 4, 1, 10, 256);
        QVERIFY(bm.isValid());
        QCOMPARE(darkOcean.size(), QSize(256, 256));
        QCOMPARE(lightOcean.size(), QSize(256, 256));
        QVERIFY(darkOcean.pixelColor(128, 128).blue() > darkOcean.pixelColor(128, 128).red());
        QVERIFY(darkOcean.pixelColor(128, 128).lightness() < 55);
        QVERIFY(lightOcean.pixelColor(128, 128).blue() > lightOcean.pixelColor(128, 128).red());
        QVERIFY(lightOcean.pixelColor(128, 128).lightness() > 175);

        // 1b. Standalone embedded resource fallback: works even when the binary is copied
        //     into an isolated directory with no external share/ directory nearby.
        QCOMPARE(chitra::Basemap::findBasemapFile(QStringLiteral("/nonexistent/bin")),
                 QStringLiteral(":/basemap/world.cbm"));
        const QResource embeddedRes(QStringLiteral(":/basemap/world.cbm"));
        QVERIFY(embeddedRes.isValid());
        QCOMPARE(embeddedRes.compressionAlgorithm(), QResource::NoCompression);
        chitra::Basemap embeddedBm(QStringLiteral(":/basemap/world.cbm"));
        const QImage embeddedSf = embeddedBm.renderTile("dark", 6, 10, 24, 256);
        QVERIFY(!embeddedSf.isNull());
        QVERIFY(hasColorNear(embeddedSf, QColor("#132030"), 14));
        QVERIFY(hasColorNear(embeddedSf, QColor("#232A32"), 12));

        // 2. San Francisco Bay Area coastal tile at z=6 (x=10, y=24) has BOTH ocean & land
        //    plus bathymetry/relief/border detail in both dark and light themes.
        const QImage sfDark = bm.renderTile("dark", 6, 10, 24, 512);
        const QImage sfLight = bm.renderTile("light", 6, 10, 24, 512);
        QVERIFY(!sfDark.isNull());
        QVERIFY(!sfLight.isNull());
        QVERIFY(hasColorNear(sfDark, QColor("#132030"), 14));  // dark ocean
        QVERIFY(hasColorNear(sfDark, QColor("#232A32"), 12));  // dark land
        QVERIFY(hasColorNear(sfLight, QColor("#D4E3F0"), 16)); // light ocean
        QVERIFY(hasColorNear(sfLight, QColor("#F2F0EB"), 12)); // light land
        QVERIFY(sfDark != sfLight);

        // 3. Overzoomed city-level tile (San Francisco z=10, x=163, y=395) still renders land + water
        const QImage sfZ10 = bm.renderTile("dark", 10, 163, 395, 512);
        QVERIFY(!sfZ10.isNull());
        QVERIFY(hasColorNear(sfZ10, QColor("#132030"), 14));
        QVERIFY(hasColorNear(sfZ10, QColor("#232A32"), 12));

        // 3b. Screen-space labels include marine oceans + GeoNames towns, offline reverse geocoding
        //     and offline place search return accurate results.
        const auto worldLabels = bm.visibleLabels(0.5, 0.45, 2.0, 1280, 800);
        bool sawCountry = false;
        bool sawMarine = false;
        for (const auto &l : worldLabels) {
            if (l.kind == chitra::Basemap::LabelCountry)
                sawCountry = true;
            if (l.kind == chitra::Basemap::LabelMarine)
                sawMarine = true;
        }
        QVERIFY(sawCountry);
        QVERIFY(sawMarine);
        QCOMPARE(bm.nearestPlaceName(37.7749, -122.4194), QString("San Francisco"));
        const QVariantList tokyoHits = bm.searchPlaces(QStringLiteral("Tokyo"), 5);
        QVERIFY(!tokyoHits.isEmpty());
        QCOMPARE(tokyoHits.first().toMap().value("name").toString(), QString("Tokyo"));
        // Verify GeoNames cities15000 town lookup works (e.g. Palo Alto)
        const QVariantList paHits = bm.searchPlaces(QStringLiteral("Palo Alto"), 5);
        QVERIFY(!paHits.isEmpty());
        QCOMPARE(paHits.first().toMap().value("name").toString(), QString("Palo Alto"));

        // 4. Unload releases memory and transparently reloads on next render
        bm.unload();
        QVERIFY(!bm.isValid());
        const QImage sfDarkReloaded = bm.renderTile("dark", 6, 10, 24, 512);
        QVERIFY(bm.isValid());
        QCOMPARE(sfDarkReloaded, sfDark);

        // Zoomed-out tiles are coastline-heavy. A coast pen wider than 1 device px sends
        // them down Qt's general stroker and makes them pop in one by one. Compare against
        // 256 px (always a hairline) so the bound holds on any machine: 384 px costs
        // about 1.5x as much when healthy and over 6x when broken.
        auto renderWorldMs = [&bm](int px) {
            QElapsedTimer timer;
            timer.start();
            for (int y = 0; y < 2; ++y) {
                for (int x = 0; x < 2; ++x)
                    bm.renderTile("dark", 1, x, y, px);
            }
            return timer.nsecsElapsed() / 1e6;
        };
        renderWorldMs(256); // warm the decoded source tiles
        // Fastest of a few interleaved runs: other load only ever adds time, and a burst
        // during one sample must not decide the ratio. Every run counts; none is retried.
        double smallMs = std::numeric_limits<double>::max();
        double largeMs = std::numeric_limits<double>::max();
        for (int run = 0; run < 3; ++run) {
            smallMs = std::min(smallMs, renderWorldMs(256));
            largeMs = std::min(largeMs, renderWorldMs(384));
        }
        QVERIFY2(largeMs < smallMs * 3.5,
                 qPrintable(QStringLiteral("world tiles: %1 ms at 256 px, %2 ms at 384 px")
                                .arg(smallMs).arg(largeMs)));

        // 5. Missing and corrupt basemap files fail gracefully without crashing
        QTemporaryDir dir;
        chitra::Basemap missing(dir.filePath("does-not-exist.cbm"));
        QVERIFY(!missing.ensureLoaded());
        QVERIFY(missing.renderTile("dark", 2, 1, 1, 256).isNull());

        const QString badMagicPath = dir.filePath("bad-magic.cbm");
        {
            QFile f(badMagicPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("NOPE12345678901234567890");
        }
        chitra::Basemap badMagic(badMagicPath);
        QVERIFY(!badMagic.ensureLoaded());
        QVERIFY(badMagic.renderTile("dark", 2, 1, 1, 256).isNull());

        // Truncated valid file must also be rejected cleanly
        const QString truncPath = dir.filePath("truncated.cbm");
        {
            QFile src(basemapPath);
            QVERIFY(src.open(QIODevice::ReadOnly));
            QFile dst(truncPath);
            QVERIFY(dst.open(QIODevice::WriteOnly));
            dst.write(src.read(128));
        }
        chitra::Basemap truncated(truncPath);
        QVERIFY(!truncated.ensureLoaded());
        QVERIFY(truncated.renderTile("dark", 2, 1, 1, 256).isNull());

        // MapTileProvider with missing basemap completes with transparent fallback tile (no hang/crash)
        chitra::MapTileProvider missingProv(dir.filePath("nope.cbm"));
        std::unique_ptr<QQuickImageResponse> fallbackResp(missingProv.requestImageResponse("dark/2/1/1", QSize(256, 256)));
        QSignalSpy fallbackDone(fallbackResp.get(), &QQuickImageResponse::finished);
        QTRY_COMPARE(fallbackDone.count(), 1);
        std::unique_ptr<QQuickTextureFactory> fallbackTex(fallbackResp->textureFactory());
        QVERIFY(fallbackTex != nullptr);
        QCOMPARE(fallbackTex->image().pixelColor(0, 0).alpha(), 0);
    }

    void heroPickerRanksQualityAndSpreadsAcrossTime() {
        // The flags about names come from the catalog query, whatever the name's case.
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        QVector<SyncRow> named;
        const QVector<QPair<QString, int>> names{
            {"Screenshot 2015.png", chitra::FlagScreenshotName | chitra::FlagPngName},
            {"SCREEN SHOT 1.jpg", chitra::FlagScreenshotName},
            {"RPReplay_Final1.MP4", chitra::FlagScreenshotName},
            {"IMG_0001.PNG", chitra::FlagPngName},
            {"my screenshot.jpg", chitra::FlagNone},
            {"IMG_png", chitra::FlagNone},
        };
        QByteArray rename = "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES ('icloud', 'A', 'PrimarySync', 'album', 'A');";
        for (int i = 0; i < names.size(); ++i) {
            named.push_back({QString("n%1").arg(i), 20150614, 1434240000000LL - i});
            rename += "UPDATE masters SET filename = '" + names[i].first.toUtf8() + "' WHERE master_id = 'm-n" + QByteArray::number(i) + "';"
                "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A', 'n" + QByteArray::number(i) + "');";
        }
        QVERIFY(seedICloudCatalog(dbPath, named));
        QVERIFY(execSql(dbPath, rename));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CatalogFilter album;
        album.albumSourceId = "icloud";
        album.albumId = "A";
        for (const chitra::CatalogFilter &filter : {chitra::CatalogFilter(), album}) {
            chitra::GridPhotos read;
            QVERIFY(db.streamGridAssets(filter, -1, [&](const chitra::GridAssetRow &row) { read.add(row); return true; }));
            QCOMPARE(read.size(), names.size());
            for (int i = 0; i < read.size(); ++i) {
                QCOMPARE(read.photo(i).string(chitra::GridText::Filename), names[i].first);
                QCOMPARE(int(read.items[i].flags), names[i].second);
                QCOMPARE(int(read.photo(i).toLightAsset().flags), int(chitra::FlagNone)); // the grid's own
            }
        }

        auto makeRow = [](const std::string &id, int localDay, qint64 epochMs, int w, int h, int flags) {
            chitra::GridAsset a;
            a.localDay = localDay;
            a.captureEpochMs = epochMs;
            a.setSize(w, h);
            a.flags = quint8(flags);
            return std::pair(a, id);
        };
        chitra::GridText text;
        const auto store = [](chitra::GridText &to, const std::pair<chitra::GridAsset, std::string> &p) {
            return to.add({p.first, "icloud", p.second, "IMG.HEIC", "tc", "", ""});
        };
        auto makeAsset = [&](const std::string &id, int localDay, qint64 epochMs, int w, int h, int flags) {
            return store(text, makeRow(id, localDay, epochMs, w, h, flags));
        };
        constexpr int kShot = chitra::FlagScreenshotName | chitra::FlagPngName;

        const auto fav = makeAsset("fav", 20150614, 1434240000000LL, 4032, 3024, chitra::FlagFavorite);
        const auto edited = makeAsset("ed", 20150614, 1434240001000LL, 4032, 3024, chitra::FlagEdited);
        const auto live = makeAsset("lv", 20150614, 1434240002000LL, 4032, 3024, chitra::FlagLivePhoto);
        const auto plain = makeAsset("pl", 20150614, 1434240003000LL, 4032, 3024, chitra::FlagNone);
        const auto video = makeAsset("vd", 20150614, 1434240004000LL, 1920, 1080, chitra::FlagVideo);
        const auto tiny = makeAsset("tn", 20150614, 1434240005000LL, 400, 300, chitra::FlagNone);
        const auto shot = makeAsset("ss", 20150614, 1434240006000LL, 1170, 2532, kShot);

        QVERIFY(chitra::scoreHeroAsset(fav, 5, true) > chitra::scoreHeroAsset(edited, 5, true));
        QVERIFY(chitra::scoreHeroAsset(edited, 5, true) > chitra::scoreHeroAsset(live, 5, true));
        QVERIFY(chitra::scoreHeroAsset(live, 5, true) > chitra::scoreHeroAsset(plain, 5, true));
        QVERIFY(chitra::scoreHeroAsset(plain, 20, true) > chitra::scoreHeroAsset(plain, 1, true));
        QVERIFY(chitra::scoreHeroAsset(plain, 1, true) > chitra::scoreHeroAsset(video, 1, true));
        QVERIFY(chitra::scoreHeroAsset(plain, 1, true) > chitra::scoreHeroAsset(tiny, 1, true));
        QVERIFY(chitra::scoreHeroAsset(video, 1, true) > chitra::scoreHeroAsset(shot, 1, true));

        // Build a 2015 snapshot with a burst of 6 favorites in June + 1 good photo in 5 other months + screenshots.
        chitra::CatalogSnapshot snap;
        const auto shot2015 = [&](const std::string &id, int localDay, qint64 epochMs, int w, int h, int flags) {
            return store(snap.text, makeRow(id, localDay, epochMs, w, h, flags));
        };
        // Newest-first order (localDay DESC, captureEpochMs DESC)
        snap.items.push_back(shot2015("oct-shot", 20151010, 1444435201000LL, 1170, 2532, kShot));
        snap.items.push_back(shot2015("oct-good", 20151010, 1444435200000LL, 4032, 3024, chitra::FlagLivePhoto));
        snap.items.push_back(shot2015("aug-good", 20150805, 1438732800000LL, 4032, 3024, chitra::FlagEdited));
        // Burst in June 2015 across 3 days
        for (int b = 5; b >= 0; --b) {
            snap.items.push_back(shot2015("jun-d20-" + std::to_string(b),
                                           20150620, 1434758400000LL + b * 1000, 3024, 4032, chitra::FlagFavorite));
        }
        snap.items.push_back(shot2015("jun-d14-hero", 20150614, 1434240000000LL, 4032, 3024,
                                       chitra::FlagFavorite | chitra::FlagEdited));
        snap.items.push_back(shot2015("jun-d02-still", 20150602, 1433203200000LL, 4032, 3024, chitra::FlagLivePhoto));
        snap.items.push_back(shot2015("apr-good", 20150412, 1428796800000LL, 4032, 3024, chitra::FlagNone));
        snap.items.push_back(shot2015("feb-good", 20150208, 1423353600000LL, 4032, 3024, chitra::FlagNone));
        snap.loaded = snap.size();
        snap.rebuildDays();

        // Year heroes (5 slots): must spread across 5 distinct months and promote the landscape hero to slot 0!
        const QVector<int> yearPicks = chitra::pickYearHeroes(snap, 2015, 5);
        QCOMPARE(yearPicks.size(), 5);
        QCOMPARE(snap.photo(yearPicks[0]).assetId(), QString("jun-d14-hero"));
        QSet<int> pickedMonths;
        for (int idx : yearPicks) {
            QVERIFY(snap.photo(idx).assetId() != QString("oct-shot"));
            pickedMonths.insert((snap.items[idx].localDay / 100) % 100);
        }
        QCOMPARE(pickedMonths.size(), 5);

        // Month heroes for June 2015 (3 slots): must spread across 3 distinct days (not 3 from the d20 burst)!
        const QVector<int> monthPicks = chitra::pickMonthHeroes(snap, 2015, 6, 3);
        QCOMPARE(monthPicks.size(), 3);
        QCOMPARE(snap.photo(monthPicks[0]).assetId(), QString("jun-d14-hero"));
        QSet<int> pickedDays;
        for (int idx : monthPicks)
            pickedDays.insert(snap.items[idx].localDay);
        QCOMPARE(pickedDays.size(), 3);
    }

    void photoRowModelYearBucketsDenseModeAndSummaries() {
        chitra::PhotoRowModel model;
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.setColumns(4);

        QVector<chitra::LightAsset> assets;
        auto addDay = [&](int year, int month, int day, int count, bool fav) {
            const qint64 baseMs = QDateTime(QDate(year, month, day), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            for (int i = 0; i < count; ++i) {
                chitra::LightAsset a;
                a.sourceId = QStringLiteral("icloud");
                a.assetId = QStringLiteral("%1-%2-%3-%4").arg(year).arg(month).arg(day).arg(i);
                a.filename = QStringLiteral("IMG_%1.HEIC").arg(i);
                a.localDay = year * 10000 + month * 100 + day;
                a.captureEpochMs = baseMs - i * 1000;
                a.width = 4032;
                a.height = 3024;
                a.flags = (fav && i == 0) ? chitra::FlagFavorite : chitra::FlagNone;
                assets.push_back(a);
            }
        };

        // Uneven multi-year catalog with empty months between 2026-12, 2024-05, and 2015-06.
        addDay(2026, 12, 5, 6, true);
        addDay(2024, 5, 18, 5, false);
        addDay(2015, 6, 14, 7, true);
        addDay(2015, 6, 10, 2, false);
        QVERIFY(model.setAssets(assets));

        const QVariantList yb = model.yearBuckets();
        QCOMPARE(yb.size(), 3);
        QCOMPARE(yb[0].toMap().value("year").toInt(), 2026);
        QCOMPARE(yb[1].toMap().value("year").toInt(), 2024);
        QCOMPARE(yb[2].toMap().value("year").toInt(), 2015);
        QCOMPARE(yb[2].toMap().value("count").toInt(), 9);
        const QVariantList months2015 = yb[2].toMap().value("months").toList();
        QCOMPARE(months2015.size(), 12);
        QCOMPARE(months2015[5].toMap().value("count").toInt(), 9);   // June
        QCOMPARE(months2015[0].toMap().value("count").toInt(), 0);   // January (empty)
        QVERIFY(months2015[5].toMap().value("hasPhotos").toBool());
        QVERIFY(!months2015[0].toMap().value("hasPhotos").toBool());

        // Jumping to an empty month in 2015 (e.g. Jan 2015) lands on nearest non-empty month in 2015 (Jun 2015), not row 0!
        const int jun2015Row = model.firstRowForYearMonth(2015, 6);
        QVERIFY(jun2015Row > 0);
        QCOMPARE(model.firstRowForYearMonth(2015, 1), jun2015Row);
        QCOMPARE(model.firstRowForYear(2015), jun2015Row);
        QCOMPARE(model.yearForRow(jun2015Row), 2015);
        QCOMPARE(model.monthForRow(jun2015Row), 6);

        // Dense All Photos mode: headerless rows (20 assets / 4 cols = 5 rows), incremental resize works!
        model.setDenseMode(true);
        QVERIFY(model.denseMode());
        QCOMPARE(model.rowCount(), 5);
        for (int r = 0; r < model.rowCount(); ++r)
            QVERIFY(!model.rowAt(r).isHeader);
        const int denseJunRow = model.firstRowForYearMonth(2015, 6);
        QCOMPARE(denseJunRow, model.rowForAssetIndex(11)); // first 2015-06 asset sits in this dense row
        QCOMPARE(model.yearForRow(denseJunRow + 1), 2015);
        model.setColumns(5);
        QCOMPARE(model.rowCount(), 4);
        model.setColumns(3);
        QCOMPARE(model.rowCount(), 7);
        model.setDenseMode(false);
        QVERIFY(!model.denseMode());

        // Summaries build cleanly on demand with smart heroes.
        const QVariantList yearSums = model.buildYearSummaries();
        QCOMPARE(yearSums.size(), 3);
        QCOMPARE(yearSums[2].toMap().value("year").toInt(), 2015);
        QVERIFY(!yearSums[2].toMap().value("heroes").toList().isEmpty());
        const QVariantList monthSums = model.buildMonthSummaries();
        QCOMPARE(monthSums.size(), 3);
        QCOMPARE(monthSums[2].toMap().value("month").toInt(), 6);
    }

    // The timeline rail rebuilds every year/month delegate when yearBuckets notifies, so a
    // resize (column change) or dense toggle must not notify; new photos must.
    void photoRowModelYearBucketsNotifyOnlyOnContentChange() {
        chitra::PhotoRowModel model;
        model.setColumns(4);
        auto asset = [](int year, int month, int day, int i) {
            chitra::LightAsset a;
            a.sourceId = QStringLiteral("icloud");
            a.assetId = QStringLiteral("%1-%2-%3-%4").arg(year).arg(month).arg(day).arg(i);
            a.filename = QStringLiteral("IMG_%1.HEIC").arg(i);
            a.localDay = year * 10000 + month * 100 + day;
            a.captureEpochMs = QDateTime(QDate(year, month, day), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
            a.width = 4032;
            a.height = 3024;
            return a;
        };
        QVector<chitra::LightAsset> assets;
        for (int i = 0; i < 9; ++i)
            assets.push_back(asset(2024, 5, 18, i));
        for (int i = 0; i < 7; ++i)
            assets.push_back(asset(2019, 3, 2, i));

        QSignalSpy spy(&model, &chitra::PhotoRowModel::yearBucketsChanged);
        QVERIFY(model.setAssets(assets));
        QCOMPARE(spy.count(), 1);
        const QVariantList before = model.yearBuckets();
        QCOMPARE(before.size(), 2);

        model.setColumns(3);
        model.setColumns(7);
        model.setDenseMode(true);
        model.setDenseMode(false);
        QCOMPARE(spy.count(), 1);
        QCOMPARE(model.yearBuckets(), before);

        assets.push_back(asset(2021, 8, 1, 0));
        QVERIFY(model.setAssets(assets));
        QCOMPARE(spy.count(), 2);
        QCOMPARE(model.yearBuckets().size(), 3);
    }

    void backendPersistsTimelineStyleAndLazySummaries() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(writeTestImage(dir.filePath("photos/p1.png"), Qt::blue, 96, 72));
        QVERIFY(seedPhotoFiles(dir.filePath("data"), {dir.filePath("photos/p1.png")}));

        {
            FakeFilePicker picker;
            chitra::Backend backend(backendOptions(dir), &picker);
            QTRY_COMPARE(backend.totalCount(), 1);

            // Default Days mode: summaries are empty (zero startup/RAM overhead).
            QCOMPARE(backend.gridGranularity(), QString("days"));
            QVERIFY(backend.yearSummaries().isEmpty());
            QVERIFY(backend.monthSummaries().isEmpty());

            // Switching to Years / Months populates lazily; returning to Days clears them.
            backend.setGridGranularity("years");
            QCOMPARE(backend.yearSummaries().size(), 1);
            QVERIFY(backend.monthSummaries().isEmpty());
            backend.setGridGranularity("months");
            QCOMPARE(backend.monthSummaries().size(), 1);
            QVERIFY(backend.yearSummaries().isEmpty());
            backend.setGridGranularity("days");
            QVERIFY(backend.yearSummaries().isEmpty());
            QVERIFY(backend.monthSummaries().isEmpty());

            // Toggle timeline style & pin preference and confirm persistence.
            QCOMPARE(backend.timelineStyle(), QString("fisheye"));
            QVERIFY(backend.heatmapPinned());
            backend.toggleTimelineStyle();
            QCOMPARE(backend.timelineStyle(), QString("heatmap"));
            backend.setHeatmapPinned(false);
            QVERIFY(!backend.heatmapPinned());
        }

        // Fresh Backend instance reloads persisted timeline style and pin state.
        FakeFilePicker picker2;
        chitra::Backend reloaded(backendOptions(dir), &picker2);
        QCOMPARE(reloaded.timelineStyle(), QString("heatmap"));
        QVERIFY(!reloaded.heatmapPinned());
    }

    void authenticatedSessionQueuesMissingAlbumCovers() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            for (const QString &sid : {QString("icloud"), QString("icloud_shared")}) {
                QVERIFY(db.upsertSource({sid, sid, sid, "{}", 0, 0}));
                chitra::LightAsset asset;
                asset.sourceId = sid;
                asset.assetId = sid + "-cover";
                asset.filename = "cover.jpg";
                asset.captureEpochMs = 1700000000000LL;
                asset.localDay = 20231114;
                QVERIFY(fixtures::seedAssets(db, sid, {asset}));
                const QString kind = sid == "icloud" ? "album" : "shared";
                QVERIFY(db.upsertAlbum({sid, "album-1", "", kind, "Trip", "", 0, true, asset.assetId, 1}));
                // Same cover in two albums should be requested only once.
                QVERIFY(db.upsertAlbum({sid, "album-2", "", kind, "Other Trip", "", 1, true, asset.assetId, 1}));
            }
        }
        const QString logPath = dir.filePath("requests.jsonl");
        const QString mock = dir.filePath("mock-sync");
        QVERIFY(write(mock, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "log = Path(args[args.index('--db') + 1]).parent.parent / 'requests.jsonl'\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    if msg.get('cmd') == 'auth_resume':\n"
            "        print(json.dumps({'event':'auth_state','state':'authenticated'}), flush=True)\n"
            "    elif msg.get('cmd') == 'fetch_assets':\n"
            "        with log.open('a') as f: f.write(json.dumps(msg) + '\\n')\n"
            "    elif msg.get('cmd') == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.syncExecutable = mock;
        opts.autoStartICloud = true;
        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        auto requested = [&] {
            QStringList ids;
            QFile file(logPath);
            if (file.open(QIODevice::ReadOnly)) {
                while (!file.atEnd()) {
                    const auto msg = QJsonDocument::fromJson(file.readLine()).object();
                    if (msg.value("tier").toString() == "thumb") {
                        for (const auto &id : msg.value("asset_ids").toArray())
                            ids.push_back(id.toString());
                    }
                }
            }
            ids.sort();
            return ids;
        };
        QTRY_COMPARE(requested(), QStringList({"icloud-cover", "icloud_shared-cover"}));
    }

    void albumsSortingPersistenceAndFolderAggregation() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));

            auto mk = [](const QString &sid, const QString &aid, int day, qint64 ts) {
                chitra::LightAsset a;
                a.sourceId = sid;
                a.assetId = aid;
                a.filename = aid + ".jpg";
                a.localDay = day;
                a.captureEpochMs = ts;
                a.width = 400;
                a.height = 300;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                mk("icloud", "a-old1", 20240101, 1704067200000LL),
                mk("icloud", "a-old2", 20240102, 1704153600000LL),
                mk("icloud", "a-old3", 20240103, 1704240000000LL),
                mk("icloud", "a-mid1", 20250601, 1748736000000LL),
                mk("icloud", "a-new1", 20261101, 1793491200000LL),
            }));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {
                mk("icloud_shared", "s-old1", 20230501, 1682899200000LL),
                mk("icloud_shared", "s-old2", 20230502, 1682985600000LL),
                mk("icloud_shared", "s-new1", 20261201, 1796083200000LL),
            }));

            // User albums with distinct positions, counts, names, and capture timestamps:
            //   "Zebra Old":   pos=0, 3 photos, max ts=2024-01-03
            //   "Alpha Empty": pos=1, 0 photos, empty
            //   "Trips" folder (pos=2) containing "Mid Trip" (1 photo, 2025-06-01)
            //   "Beta New":    pos=3, 1 photo, max ts=2026-11-01
            QVERIFY(db.upsertAlbum({"icloud", "u-zebra", "PrimarySync", "album", "Zebra Old", "", 0, true, "a-old3", 3}));
            QVERIFY(db.replaceAlbumAssets("icloud", "u-zebra", {"a-old1", "a-old2", "a-old3"}));
            QVERIFY(db.upsertAlbum({"icloud", "u-empty", "PrimarySync", "album", "Alpha Empty", "", 1, true, "", 0}));
            QVERIFY(db.upsertAlbum({"icloud", "f-trips", "PrimarySync", "folder", "Trips", "", 2, true, "", 0}));
            QVERIFY(db.upsertAlbum({"icloud", "u-mid", "PrimarySync", "album", "Mid Trip", "f-trips", 0, true, "a-mid1", 1}));
            QVERIFY(db.replaceAlbumAssets("icloud", "u-mid", {"a-mid1"}));
            QVERIFY(db.upsertAlbum({"icloud", "u-beta", "PrimarySync", "album", "Beta New", "", 3, true, "a-new1", 1}));
            QVERIFY(db.replaceAlbumAssets("icloud", "u-beta", {"a-new1"}));

            // Shared albums:
            //   "Old Big": pos=0, 2 photos, 2023-05-02
            //   "Zero Shared": pos=1, 0 photos
            //   "Recent Small": pos=2, 1 photo, 2026-12-01
            QVERIFY(db.upsertAlbum({"icloud_shared", "sh-old", "SharedStream:sh-old", "shared", "Old Big", "", 0, true, "s-old2", 2}));
            QVERIFY(db.replaceAlbumAssets("icloud_shared", "sh-old", {"s-old1", "s-old2"}));
            QVERIFY(db.upsertAlbum({"icloud_shared", "sh-zero", "SharedStream:sh-zero", "shared", "Zero Shared", "", 1, true, "", 0}));
            QVERIFY(db.upsertAlbum({"icloud_shared", "sh-new", "SharedStream:sh-new", "shared", "Recent Small", "", 2, true, "s-new1", 1}));
            QVERIFY(db.replaceAlbumAssets("icloud_shared", "sh-new", {"s-new1"}));
        }

        auto ids = [](const QVariantList &list) {
            QStringList out;
            for (const QVariant &v : list)
                out.push_back(v.toMap().value("albumId").toString());
            return out;
        };

        {
            chitra::Backend backend(opts, new FakeFilePicker);
            // Default: chronologically last updated ("recent"), populated before empty,
            // folder aggregated from its child's 2025 timestamp.
            QCOMPARE(backend.albumSortOrder(), QString("recent"));
            QTRY_COMPARE(ids(backend.userAlbums()), QStringList({"u-beta", "f-trips", "u-mid", "u-zebra", "u-empty"}));
            QCOMPARE(ids(backend.sharedAlbums()), QStringList({"sh-new", "sh-old", "sh-zero"}));

            // Sort by count (most photos first, tie-broken by recency)
            backend.setAlbumSortOrder("count");
            QCOMPARE(ids(backend.userAlbums()), QStringList({"u-zebra", "u-beta", "f-trips", "u-mid", "u-empty"}));
            QCOMPARE(ids(backend.sharedAlbums()), QStringList({"sh-old", "sh-new", "sh-zero"}));

            // Sort alphabetical A-Z
            backend.setAlbumSortOrder("name_asc");
            QCOMPARE(ids(backend.userAlbums()), QStringList({"u-empty", "u-beta", "f-trips", "u-mid", "u-zebra"}));
            QCOMPARE(ids(backend.sharedAlbums()), QStringList({"sh-old", "sh-new", "sh-zero"}));

            // Sort alphabetical Z-A
            backend.setAlbumSortOrder("name_desc");
            QCOMPARE(ids(backend.userAlbums()), QStringList({"u-zebra", "f-trips", "u-mid", "u-beta", "u-empty"}));
            QCOMPARE(ids(backend.sharedAlbums()), QStringList({"sh-zero", "sh-new", "sh-old"}));

            // Apple Order (CloudKit position)
            backend.setAlbumSortOrder("custom");
            QCOMPARE(ids(backend.userAlbums()), QStringList({"u-zebra", "u-empty", "f-trips", "u-mid", "u-beta"}));
            QCOMPARE(ids(backend.sharedAlbums()), QStringList({"sh-old", "sh-zero", "sh-new"}));

            // Leave set to name_asc to verify persistence across restart
            backend.setAlbumSortOrder("name_asc");
        }

        // The album lists come from the background catalog read: the GUI never queries
        // SQLite for them. A fake sidecar announces album changes the way chitra-sync does.
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'sync_start':\n"
            "        emit({'event': 'albums_updated'})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        chitra::Backend reloaded(opts, new FakeFilePicker);
        QCOMPARE(reloaded.albumSortOrder(), QString("name_asc"));
        QTRY_COMPARE(ids(reloaded.userAlbums()), QStringList({"u-empty", "u-beta", "f-trips", "u-mid", "u-zebra"}));
        QTRY_COMPARE(reloaded.authState(), QString("authenticated"));

        // Adding old photos / modifying an album today must outrank newer captures
        // in an untouched album. Keep that remote date when a later sync omits it.
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            chitra::AlbumInfo album{"icloud", "u-zebra", "PrimarySync", "album", "Zebra Old", "", 0, true, "a-old3", 3};
            album.remoteUpdatedEpochMs = 1800000000000LL;
            QVERIFY(db.upsertAlbum(album));
            album.remoteUpdatedEpochMs = 0;
            QVERIFY(db.upsertAlbum(album));
            chitra::AlbumInfo shared{"icloud_shared", "sh-old", "SharedStream:sh-old", "shared", "Old Big", "", 0, true, "s-old2", 2};
            shared.remoteUpdatedEpochMs = 1800000000000LL;
            QVERIFY(db.upsertAlbum(shared));
        }
        // Re-sorting uses the albums already read; the change shows once sync reports it.
        reloaded.setAlbumSortOrder("recent");
        reloaded.refreshNow();
        QTRY_COMPARE(ids(reloaded.userAlbums()), QStringList({"u-zebra", "u-beta", "f-trips", "u-mid", "u-empty"}));
        QCOMPARE(ids(reloaded.sharedAlbums()), QStringList({"sh-old", "sh-new", "sh-zero"}));
    }

    // #10: a zoomed region decodes exactly the displayed pixels, for every EXIF orientation.
    void regionDecoderMatchesOrientedJpegPixels() {
        QTemporaryDir dir;
        const QImage pattern = zoomPattern(160, 96);
        const QRect rect(24, 16, 64, 40);
        QByteArray plainJpeg;
        {
            QBuffer buf(&plainJpeg);
            QVERIFY(buf.open(QIODevice::WriteOnly));
            QVERIFY(pattern.save(&buf, "JPEG", 100));
        }
        QSet<int> seen;
        for (int exif = 1; exif <= 8; ++exif) {
            const QString path = dir.filePath(QStringLiteral("o%1.jpg").arg(exif));
            QVERIFY(write(path, jpegWithExifOrientation(plainJpeg, exif)));
            QImageReader probe(path);
            const int transform = int(probe.transformation());
            if (exif != 1 && transform == int(QImageIOHandler::TransformationNone))
                continue;
            seen.insert(transform);
            QImageReader full(path);
            full.setAutoTransform(true);
            const QImage oracle = full.read().convertToFormat(QImage::Format_RGB32);
            QVERIFY2(!oracle.isNull(), qPrintable(path));
            QCOMPARE(chitra::region::orientedSize(path), oracle.size());

            const QRect r = rect.intersected(oracle.rect());
            const QImage region = chitra::region::decodeRegion(path, r, r.size());
            QVERIFY2(!region.isNull(), qPrintable(path));
            QCOMPARE(region.size(), r.size());
            QVERIFY2(meanAbsDiff(region, oracle.copy(r)) < 3.0, qPrintable(QStringLiteral("orientation %1").arg(exif)));

            // Scaled down to fit the requested output (the screen), same picture.
            const QSize half(r.width() / 2, r.height() / 2);
            const QImage small = chitra::region::decodeRegion(path, r, half);
            QCOMPARE(small.size(), chitra::region::regionOutputSize(r.size(), half));
            const QImage expected = oracle.copy(r).scaled(small.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            QVERIFY2(meanAbsDiff(small, expected) < 8.0, qPrintable(QStringLiteral("scaled orientation %1").arg(exif)));
        }
        QVERIFY2(seen.size() >= 2, "JPEG reader must honor the injected EXIF orientation");

        // Never upscaled past the source pixels; rects are clipped to the image.
        const QString plain = dir.filePath("o1.jpg");
        QCOMPARE(chitra::region::decodeRegion(plain, QRect(150, 90, 40, 40), QSize(400, 400)).size(), QSize(10, 6));
        QVERIFY(chitra::region::decodeRegion(plain, QRect(500, 500, 10, 10), QSize(10, 10)).isNull());
        QVERIFY(chitra::region::decodeRegion(dir.filePath("missing.jpg"), rect, rect.size()).isNull());
        QVERIFY(!chitra::region::orientedSize(dir.filePath("missing.jpg")).isValid());
        QVERIFY(chitra::region::decodeRegion(plain, rect, rect.size(), [] { return true; }).isNull());
        // JPEGs never load libheif and its codecs (~6 MB RSS). Runs before the HEIF test.
        QVERIFY(!chitra::region::heifLoadAttempted());
    }

    // #10: formats that can only decode whole refuse huge images instead of spiking RAM.
    void regionDecoderRefusesHugeWholeImageDecodes() {
        QTemporaryDir dir;
        // A PPM header claiming 6000x5000 (30 MP). Qt reports the size without pixel data;
        // a truncated PNG does not.
        const QString path = dir.filePath("huge.ppm");
        QVERIFY(write(path, QByteArray("P6\n6000 5000\n255\n")));
        QCOMPARE(chitra::region::orientedSize(path), QSize(6000, 5000));
        QVERIFY(qint64(6000) * 5000 > chitra::region::kMaxWholeDecodePixels);
        QVERIFY(chitra::region::decodeRegion(path, QRect(0, 0, 100, 100), QSize(100, 100)).isNull());
    }

    // #10: HEIC grids decode only the overlapping tiles, in displayed orientation.
    void regionDecoderReadsHeifGridTiles() {
#ifndef CHITRA_HAVE_LIBHEIF
        QSKIP("built without libheif");
#else
        QVERIFY(chitra::region::hasTiledHeif());
        heif_encoder *encoder = nullptr;
        heif_context *probe = heif_context_alloc();
        const bool canEncode = heif_context_get_encoder_for_format(probe, heif_compression_HEVC, &encoder).code == heif_error_Ok;
        if (encoder)
            heif_encoder_release(encoder);
        heif_context_free(probe);
        if (!canEncode)
            QSKIP("no HEVC encoder to build the fixture");

        QTemporaryDir dir;
        // 2x2 grid of 64 px tiles: red, green / blue, white.
        const QList<QColor> colors{Qt::red, Qt::green, Qt::blue, Qt::white};
        for (const auto &[orientation, name] : {std::pair{heif_orientation_normal, "n"}, std::pair{heif_orientation_rotate_90_cw, "r"}}) {
            const QString path = dir.filePath(QStringLiteral("grid-%1.heic").arg(name));
            QVERIFY(writeHeifGrid(path, colors, 64, orientation));

            const QSize size = chitra::region::orientedSize(path);
            QCOMPARE(size, QSize(128, 128));
            // Oracle: the whole image through the system HEIF plugin.
            QImageReader full(path);
            full.setAutoTransform(true);
            const QImage oracle = full.read().convertToFormat(QImage::Format_RGB32);
            if (oracle.isNull())
                QSKIP("no Qt HEIF image plugin for the oracle");
            QCOMPARE(oracle.size(), size);

            const QRect r(32, 32, 64, 64); // straddles all four tiles
            const QImage region = chitra::region::decodeRegion(path, r, r.size());
            QVERIFY(!region.isNull());
            QCOMPARE(region.size(), r.size());
            QVERIFY2(meanAbsDiff(region, oracle.copy(r)) < 6.0, name);
            const QImage small = chitra::region::decodeRegion(path, r, QSize(32, 32));
            QCOMPARE(small.size(), QSize(32, 32));
            QVERIFY2(meanAbsDiff(small, oracle.copy(r).scaled(32, 32, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)) < 8.0, name);

            // Pans reuse decoded tiles: the same region again comes from the tile cache and
            // matches, and releasing the cache frees them.
            QVERIFY(chitra::region::cachedTileBytes() > 0);
            const qint64 cached = chitra::region::cachedTileBytes();
            QCOMPARE(chitra::region::decodeRegion(path, r, r.size()), region);
            QCOMPARE(chitra::region::cachedTileBytes(), cached);
            chitra::region::releaseCaches();
            QCOMPARE(chitra::region::cachedTileBytes(), qint64(0));
            QCOMPARE(chitra::region::decodeRegion(path, r, r.size()), region);
        }
        // Rotated 90 CW, the top-left quadrant is the stored bottom-left tile (blue).
        const QImage rotated = chitra::region::decodeRegion(dir.filePath("grid-r.heic"), QRect(8, 8, 16, 16), QSize(16, 16));
        const QColor tl = rotated.pixelColor(8, 8);
        QVERIFY2(tl.blue() > 200 && tl.red() < 60 && tl.green() < 60, qPrintable(tl.name()));

        // A camera's grid is rarely a whole number of tiles: the padding of the right and
        // bottom tiles lands on the left or top once rotated or mirrored, and every tile then
        // starts that far further up-left. iPhone portraits are mostly rotated, so a region
        // decoded at the wrong shift showed another part of the photo while zoomed.
        const QList<std::pair<heif_orientation, const char *>> transforms{
            {heif_orientation_normal, "normal"},
            {heif_orientation_rotate_90_cw, "rotate-90"},
            {heif_orientation_rotate_180, "rotate-180"},
            {heif_orientation_rotate_270_cw, "rotate-270"},
            {heif_orientation_flip_horizontally, "mirror"},
            {heif_orientation_flip_vertically, "flip"},
            {heif_orientation_rotate_90_cw_then_flip_horizontally, "rotate-90-mirror"},
            {heif_orientation_rotate_90_cw_then_flip_vertically, "rotate-90-flip"},
        };
        for (const auto &[orientation, name] : transforms) {
            const QString path = dir.filePath(QStringLiteral("padded-%1.heic").arg(name));
            QVERIFY(writeHeifGrid(path, colors, 64, orientation, QSize(120, 100)));
            QImageReader full(path);
            full.setAutoTransform(true);
            const QImage oracle = full.read().convertToFormat(QImage::Format_RGB32);
            if (oracle.isNull())
                QSKIP("no Qt HEIF image plugin for the oracle");
            const QSize size = chitra::region::orientedSize(path);
            QCOMPARE(size, oracle.size());
            // Off-centre, so a shift by the padding moves tile edges through it.
            const QRect r(size.width() / 4, size.height() / 3, size.width() / 2, size.height() / 2);
            const QImage region = chitra::region::decodeRegion(path, r, r.size());
            QCOMPARE(region.size(), r.size());
            QVERIFY2(meanAbsDiff(region, oracle.copy(r)) < 6.0,
                     qPrintable(QStringLiteral("%1: diff %2").arg(name).arg(meanAbsDiff(region, oracle.copy(r)))));
        }
#endif
    }

    // #325 review: starting a slideshow drops the viewer's video and zoomed original, but a
    // download a copy to the clipboard still waits for carries on. After the region decoder
    // tests: asking for an original loads libheif, which they check JPEGs never do.
    void slideshowKeepsACopysDownloadAndDropsTheViewers() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset vid;
            vid.sourceId = "icloud";
            vid.assetId = "vid";
            vid.filename = "vid.mov";
            vid.captureEpochMs = 1760000010000LL;
            vid.localDay = 20251009;
            vid.flags = chitra::FlagVideo;
            chitra::LightAsset pic = vid;
            pic.assetId = "pic";
            pic.filename = "pic.jpg";
            pic.captureEpochMs -= 1000;
            pic.flags = chitra::FlagNone;
            QVERIFY(fixtures::seedAssets(db, "icloud", {vid, pic}));
        }
        const QString log = dir.filePath("commands.log");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd in ('fetch_assets', 'cancel_fetches'):\n"
            "        with open('") + log.toUtf8() + QByteArray("', 'a') as f:\n"
            "            f.write(cmd + ' ' + msg.get('tier', '') + '\\n')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_COMPARE(backend.totalCount(), 2);
        const auto logged = [&] {
            QFile f(log);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts)
                                               : QStringList();
        };

        // The viewer's video is downloading, and a copy of it waits for the same download.
        backend.openViewer(0);
        QTRY_VERIFY(logged().contains("fetch_assets video"));
        QVERIFY(backend.viewerMediaLoading());
        backend.copyAssetToClipboard();
        backend.startSlideshow();
        QVERIFY(backend.slideshowRunning());
        QVERIFY(!backend.viewerMediaLoading());
        backend.stopSlideshow();
        backend.closeViewer();

        // The zoomed photo's original: the slideshow doesn't need it, so it stops. Its request
        // is logged after anything the slideshow above sent.
        backend.openViewer(1);
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalLoading());
        QTRY_VERIFY(logged().contains("fetch_assets original"));
        QVERIFY2(!logged().contains("cancel_fetches video"), qPrintable(logged().join(", ")));
        backend.startSlideshow();
        QVERIFY(!backend.viewerOriginalLoading());
        QTRY_VERIFY2(logged().contains("cancel_fetches original"), qPrintable(logged().join(", ")));
        backend.stopSlideshow();
        backend.closeViewer();

        // Without the copy (a newer one, of the photo, replaced it), the video's download stops.
        backend.copyAssetToClipboard(1);
        backend.openViewer(0);
        QTRY_VERIFY(backend.viewerMediaLoading());
        backend.startSlideshow();
        QTRY_VERIFY2(logged().contains("cancel_fetches video"), qPrintable(logged().join(", ")));
    }

    // #10: zoom asks for the unedited original once. Edited photos never do, and a failure
    // or an offline sidecar leaves no error dialog and does not retry.
    void viewerZoomFetchesOriginalOnceAndSkipsEdited() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset plain;
            plain.sourceId = "icloud";
            plain.assetId = "plain";
            plain.filename = "IMG_0001.HEIC";
            plain.captureEpochMs = 1760000030000LL;
            plain.localDay = 20251009;
            plain.width = 4032;
            plain.height = 3024;
            chitra::LightAsset edited;
            edited.sourceId = "icloud";
            edited.assetId = "edited";
            edited.filename = "IMG_0002.HEIC";
            edited.captureEpochMs = 1760000020000LL;
            edited.localDay = 20251009;
            edited.width = 2048;
            edited.height = 1536;
            edited.flags = chitra::FlagEdited;
            edited.editedChecksum = "edited-deriv";
            chitra::LightAsset bad;
            bad.sourceId = "icloud";
            bad.assetId = "bad";
            bad.filename = "IMG_0003.HEIC";
            bad.captureEpochMs = 1760000010000LL;
            bad.localDay = 20251009;
            bad.width = 4032;
            bad.height = 3024;
            QVERIFY(fixtures::seedAssets(db, "icloud", {plain, edited, bad}));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("icloud|plain", chitra::CacheTier::Display, "jpg", QByteArray("display-plain")).isEmpty());
            QVERIFY(!cache.storeBytes("edited-deriv", chitra::CacheTier::Display, "jpg", QByteArray("display-edited")).isEmpty());
            QVERIFY(!cache.storeBytes("icloud|bad", chitra::CacheTier::Display, "jpg", QByteArray("display-bad")).isEmpty());
        }
        QVERIFY(execSql(dir.filePath("data/catalog.db"),
                        "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edited-deriv' "
                        "WHERE asset_id = 'edited';"));

        const QString logPath = dir.filePath("cache/fetches.log");
        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "log_path = cache_dir / 'fetches.log'\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "def note(line):\n"
            "    with log_path.open('a') as f:\n"
            "        f.write(line + '\\n')\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        tier = msg.get('tier')\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            note(tier + ' ' + aid + ' ' + msg.get('priority', ''))\n"
            "            if tier != 'original':\n"
            "                continue\n"
            "            if aid == 'bad':\n"
            "                emit({'event': 'asset_failed', 'asset_id': aid, 'tier': 'original', 'reason': 'CDN said no'})\n"
            "                continue\n"
            "            rel = 'original/aa/bb/' + aid + '.jpg'\n"
            "            p = cache_dir / rel\n"
            "            p.parent.mkdir(parents=True, exist_ok=True)\n"
            "            p.write_bytes(b'original-' + aid.encode())\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'original', 'cache_key': 'icloud|' + aid, 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 3);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        const auto fetchLines = [&] {
            return QString::fromUtf8(readFile(logPath)).split('\n', Qt::SkipEmptyParts);
        };
        const auto originalCount = [&](const QString &id) {
            int n = 0;
            for (const QString &line : fetchLines())
                if (line.startsWith(QStringLiteral("original ") + id + QLatin1Char(' ')))
                    ++n;
            return n;
        };

        // A zoomed region that asks for an uncached original decodes the display image and
        // never starts the download itself: only requestViewerOriginal() can, and cancel it.
        {
            std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
            const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
            const auto resp = requestImage(provider.get(),
                                           QStringLiteral("region/icloud%7Cbad?s=original&x=0&y=0&w=0.5&h=0.5"),
                                           QSize(64, 64));
            QVERIFY(resp);
            QTest::qWait(150);
            QCOMPARE(originalCount(QStringLiteral("bad")), 0);
        }

        // Newest first: plain, edited, bad.
        backend.openViewer(0);
        QCOMPARE(backend.viewerAsset().value(QStringLiteral("assetId")).toString(), QString("plain"));
        QVERIFY(!backend.viewerOriginalLoading());
        backend.requestViewerOriginal();
        // Still checking the cache off the GUI thread: a repeat must not queue a second fetch.
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalLoading() || backend.viewerOriginalReady());
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalReady());
        QVERIFY(!backend.viewerOriginalLoading());
        QCOMPARE(backend.errorMessage(), QString());
        QCOMPARE(originalCount(QStringLiteral("plain")), 1);
        backend.requestViewerOriginal();
        QTest::qWait(150);
        QCOMPARE(originalCount(QStringLiteral("plain")), 1);

        backend.stepViewer(1);
        QCOMPARE(backend.viewerAsset().value(QStringLiteral("assetId")).toString(), QString("edited"));
        QVERIFY(!backend.viewerOriginalLoading());
        backend.requestViewerOriginal();
        QTest::qWait(150);
        QCOMPARE(originalCount(QStringLiteral("edited")), 0);
        QVERIFY(!backend.viewerOriginalLoading());
        QVERIFY(!backend.viewerOriginalReady());

        backend.stepViewer(1);
        QCOMPARE(backend.viewerAsset().value(QStringLiteral("assetId")).toString(), QString("bad"));
        backend.requestViewerOriginal();
        QTRY_VERIFY(backend.viewerOriginalFailed());
        QVERIFY(!backend.viewerOriginalLoading());
        QCOMPARE(backend.errorMessage(), QString());
        QCOMPARE(originalCount(QStringLiteral("bad")), 1);
        backend.requestViewerOriginal();
        QTest::qWait(150);
        QCOMPARE(originalCount(QStringLiteral("bad")), 1);

        backend.closeViewer();

        // Offline, and the original is not already cached: the request fails without a dialog.
        chitra::Backend offline(backendOptions(dir), &picker);
        offline.openViewer(2);
        QCOMPARE(offline.viewerAsset().value(QStringLiteral("assetId")).toString(), QString("bad"));
        offline.requestViewerOriginal();
        QTRY_VERIFY(offline.viewerOriginalFailed());
        QVERIFY(!offline.viewerOriginalLoading());
        QCOMPARE(offline.errorMessage(), QString());
    }

    void cachePathContainmentAndExportDotfileSanitization() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath("catalog.db");
        const QString cacheRoot = dir.filePath("cache");
        QDir().mkpath(cacheRoot);
        const QString outsideFile = dir.filePath("outside.txt");
        {
            QFile out(outsideFile);
            QVERIFY(out.open(QIODevice::WriteOnly));
            out.write("keep-me");
        }

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, cacheRoot);

        // Registering or looking up an escaping or absolute rel_path must fail and never delete outside files.
        QVERIFY(cache.registerExistingFile("esc1", chitra::CacheTier::Original, "../outside.txt").isEmpty());
        QVERIFY(cache.registerExistingFile("esc2", chitra::CacheTier::Original, outsideFile).isEmpty());
        db.recordCacheEntry("esc1", chitra::CacheTier::Original, "../outside.txt", 7, 1);
        db.recordCacheEntry("esc2", chitra::CacheTier::Display, outsideFile, 7, 2);
        QVERIFY(cache.lookupPath("esc1", chitra::CacheTier::Original, false).isEmpty());
        QVERIFY(cache.lookupPath("esc2", chitra::CacheTier::Display, false).isEmpty());
        QCOMPARE(cache.clearOriginalsTier(), 2);
        QVERIFY(QFileInfo::exists(outsideFile));

        // Remote filenames starting with '.' must not produce hidden dotfiles on export.
        QCOMPARE(chitra::sanitizeExportFilename(".bashrc", "asset-1"), QString("bashrc"));
        QCOMPARE(chitra::sanitizeExportFilename("...secret.jpg", "asset-1"), QString("secret.jpg"));
        QCOMPARE(chitra::sanitizeExportFilename("...", "asset-1"), QString("asset-1.jpg"));
        // Longer than a file system takes: cut between characters, extension kept.
        const QString cut = chitra::sanitizeExportFilename(QString::fromUtf8("🏔").repeated(100) + ".HEIC", "asset-1");
        QVERIFY(cut.toUtf8().size() <= 240 && cut.toUtf8().size() > 230);
        QCOMPARE(cut, QString::fromUtf8("🏔").repeated((cut.size() - 5) / 2) + ".HEIC");
        QVERIFY(chitra::sanitizeExportFilename("a." + QString(400, 'x'), "asset-1").size() <= 240);
    }

    void nonOmarchyFallbackCliFlagsAndSidecarMissing() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // Fallback theme must provide lighter_background for distinct surface contrast.
        Theme fallbackTheme(dir.filePath("no-omarchy-theme"));
        QVERIFY(fallbackTheme.colors().contains("lighter_background"));
        QVERIFY(fallbackTheme.colors().value("lighter_background").value<QColor>() != fallbackTheme.background());

        // CLI rejects unknown flags instead of silently opening the GUI, while allowing Qt flags.
        char prog[] = "chitra";
        char badFlag[] = "--not-a-flag";
        char qtFlag[] = "-platform";
        char *badArgv[] = {prog, badFlag};
        char *qtArgv[] = {prog, qtFlag};
        QVERIFY(cli::isCliInvocation(2, badArgv));
        QVERIFY(!cli::isCliInvocation(2, qtArgv));

        // Missing sidecar with autoStartICloud=true transitions to explicit sidecar_missing state.
        chitra::Backend::Options missingOpts;
        missingOpts.dataDir = dir.filePath("data-missing");
        missingOpts.cacheDir = dir.filePath("cache-missing");
        missingOpts.sessionDir = dir.filePath("session-missing");
        missingOpts.syncExecutable = QString();
        missingOpts.autoStartICloud = true;
        FakeFilePicker picker;
        chitra::Backend missingBackend(missingOpts, &picker);
        QCOMPARE(missingBackend.authState(), QString("sidecar_missing"));
        QVERIFY(missingBackend.appVersion().contains(QStringLiteral(CHITRA_VERSION)));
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
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.authState(), QString("needs_login"));

        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });

        // 0: cached video opens cleanly even while signed out.
        backend.openViewer(0);
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaError().isEmpty());
        QVERIFY(backend.viewerMediaUrl().startsWith("file:"));

        // 1: uncached video fails explicitly instead of loading forever.
        backend.stepViewer(1);
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(!backend.viewerMediaError().isEmpty());
        QVERIFY(backend.viewerMediaUrl().isEmpty());

        // 2: uncached Live Photo fails explicitly when playback is requested.
        backend.stepViewer(1);
        backend.startLivePhotoPlayback();
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(!backend.viewerMediaError().isEmpty());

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
        const QString photo = "Photo not cached while offline.", video = "Video not cached while offline.";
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
        QVERIFY(!backend.viewerMediaLoading());
        QCOMPARE(backend.viewerMediaError(), video);
        backend.closeViewer();
    }

    // #161: signed out, the sidecar holds downloads until the next sign-in. A drag, a copy or
    // the viewer says why at once instead of waiting that long; cached media still opens, and
    // thumbnails wait for the sign-in and arrive with it.
    void downloadsWithoutSessionSayWhyAndRecoverAfterSignIn() {
        const QString gone = "iCloud is offline or signed out.";
        for (const QString state : {"needs_login", "offline", "account_mismatch"}) {
            DownloadHarness h;
            QVERIFY2(h.init(state), qPrintable(state));
            h.backend->copyAssetToClipboard(1);
            QTRY_VERIFY2(!h.backend->errorMessage().isEmpty(), qPrintable(state));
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
        QVERIFY(!backend.viewerMediaLoading());
        QCOMPARE(backend.viewerMediaError(), gone);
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

        backend.beginDragOut(0);
        QTRY_VERIFY(h.fetches().contains("original sh-photo"));
        QVERIFY(h.sidecar("ready icloud_shared sh-photo original"));
        QTRY_COMPARE(h.dragLaunches, 1);
        backend.endDragGesture();

        backend.openViewer(1);
        QVERIFY(backend.viewerMediaLoading());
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
        const QString gone = "iCloud is offline or signed out.";
        DownloadHarness h;
        QVERIFY(h.init("resuming"));
        chitra::Backend &backend = *h.backend;

        auto thumb = h.image("thumb", "icloud|lib-photo");
        QSignalSpy thumbDone(thumb.get(), &QQuickImageResponse::finished);
        backend.copyAssetToClipboard(1);
        QCOMPARE(backend.noticeMessage(), QString("Downloading photo for clipboard…"));
        backend.openViewer(2);
        QVERIFY(backend.viewerMediaLoading());
        backend.beginDragOut(1);
        QTRY_VERIFY(h.fetches().contains("video lib-video"));
        QVERIFY(h.fetches().contains("display lib-photo"));
        QVERIFY(h.fetches().contains("original lib-photo"));
        QVERIFY(h.fetches().contains("thumb lib-photo"));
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
        QCOMPARE(backend.errorMessage(), QString("iCloud is offline or signed out."));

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
            const QImage original(QStringLiteral(CHITRA_SOURCE_DIR "/fixtures/cc0/") + file);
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

    void dynamicGridSizingAndZoomPersistence() {
        using namespace chitra::grid;

        // Dynamic baseline stays anchored at 168px on standard 1080p/laptop sizes and grows
        // on wider / higher-resolution monitors (1440p, 4K@1.5x, ultrawide).
        const int baseLaptop = dynamicBaseTileWidth(false, 828, 1440, 2.0);
        const int base1080 = dynamicBaseTileWidth(false, 828, 1920, 1.0);
        const int base4k = dynamicBaseTileWidth(false, 2268, 2560, 1.5);
        const int baseUltra = dynamicBaseTileWidth(false, 3148, 3440, 1.0);
        QCOMPARE(base1080, 168);
        QVERIFY(baseLaptop < base1080);
        QVERIFY(base1080 < base4k);
        QVERIFY(base4k < baseUltra);

        // Dense All Photos baseline stays noticeably denser than Days on every monitor.
        QVERIFY(dynamicBaseTileWidth(true, 1600, 1920, 1.0) < dynamicBaseTileWidth(false, 1600, 1920, 1.0));
        QVERIFY(dynamicBaseTileWidth(true, 2268, 2560, 1.5) < base4k);

        // Standard window resize sequences change column counts across every step.
        for (const double scrW : {800.0, 1280.0, 1920.0, 2560.0}) {
            const QList<double> widths = {1400, 760, 1700, 1000, 1400};
            int prevCols = -1;
            for (const double winW : widths) {
                const double usable = qMax(200.0, winW - 292.0);
                const Metrics m = computeMetrics(false, usable, scrW, 1.0, 1.0);
                QVERIFY2(m.columns != prevCols, qPrintable(QString("scr=%1 win=%2 stuck at %3").arg(scrW).arg(winW).arg(m.columns)));
                prevCols = m.columns;
            }
        }

        // Stepped column navigation has no dead steps from minColumns to maxColumns and back,
        // and opposite steps (+ / -) are exact inverses across the canonical column ladder.
        {
            const double usable = 1200.0;
            const Metrics start = computeMetrics(false, usable, 1920.0, 1.0, 1.0);
            int cur = start.columns;
            int guard = 0;
            while (int next = steppedColumns(cur, 1, start.minColumns, start.maxColumns)) {
                QVERIFY(next < cur);
                const double z = zoomForColumns(false, next, usable, 1920.0, 1.0);
                QCOMPARE(computeMetrics(false, usable, 1920.0, 1.0, z).columns, next);
                cur = next;
                QVERIFY(++guard < 30);
            }
            QCOMPARE(cur, start.minColumns);
            QCOMPARE(steppedColumns(cur, 1, start.minColumns, start.maxColumns), 0);

            guard = 0;
            QList<int> ladder;
            ladder.append(cur);
            while (int next = steppedColumns(cur, -1, start.minColumns, start.maxColumns)) {
                QVERIFY(next > cur);
                const double z = zoomForColumns(false, next, usable, 1920.0, 1.0);
                QCOMPARE(computeMetrics(false, usable, 1920.0, 1.0, z).columns, next);
                cur = next;
                ladder.append(cur);
                QVERIFY(++guard < 30);
            }
            QCOMPARE(cur, start.maxColumns);
            QCOMPARE(steppedColumns(cur, -1, start.minColumns, start.maxColumns), 0);

            // Walking back up the ladder hits the exact same rungs in reverse (strict inverse).
            for (int i = ladder.size() - 1; i > 0; --i) {
                QCOMPARE(steppedColumns(ladder[i], 1, start.minColumns, start.maxColumns), ladder[i - 1]);
                QCOMPARE(steppedColumns(ladder[i - 1], -1, start.minColumns, start.maxColumns), ladder[i]);
            }
        }

        // Wide and ultra-high-resolution displays (1080p, 4K@1x, 8K@1x) round-trip every
        // column from minColumns to maxColumns in both Days and All Photos.
        struct DisplayCase { double usable; double screen; double dpr; };
        for (const DisplayCase &dc : QList<DisplayCase>{{1600, 1920, 1.0}, {3548, 3840, 1.0}, {7400, 7680, 1.0}}) {
            for (const bool dense : {false, true}) {
                const Metrics m = computeMetrics(dense, dc.usable, dc.screen, dc.dpr, 1.0);
                QVERIFY(m.minColumns >= kMinColumns);
                QVERIFY(m.minColumns < m.maxColumns);
                for (int cols = m.minColumns; cols <= m.maxColumns; ++cols) {
                    const double z = zoomForColumns(dense, cols, dc.usable, dc.screen, dc.dpr);
                    QCOMPARE(computeMetrics(dense, dc.usable, dc.screen, dc.dpr, z).columns, cols);
                }
            }
        }

        // Auto is a step rung even when it isn't on the ladder, and maps back to exactly 1.0,
        // so + then - from Auto returns to Auto and hides Reset (0 means no step: at a limit).
        {
            const QSet<int> ladder{2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 14, 16, 19, 22, 24};
            int offLadder = 0;
            for (double usable = 600; usable <= 7600; usable += 23) {
                for (const bool dense : {false, true}) {
                    const Metrics m = computeMetrics(dense, usable, 7680, 1.0, 1.0);
                    offLadder += ladder.contains(m.columns) ? 0 : 1;
                    QCOMPARE(zoomForColumns(dense, m.columns, usable, 7680, 1.0), 1.0);
                    const int in = steppedColumns(m.columns, +1, m.minColumns, m.maxColumns, m.columns);
                    const int out = steppedColumns(m.columns, -1, m.minColumns, m.maxColumns, m.columns);
                    if (in > 0)
                        QCOMPARE(steppedColumns(in, -1, m.minColumns, m.maxColumns, m.columns), m.columns);
                    if (out > 0)
                        QCOMPARE(steppedColumns(out, +1, m.minColumns, m.maxColumns, m.columns), m.columns);
                }
            }
            QVERIFY2(offLadder > 0, "the sweep must cover an Auto count that is not a ladder rung");
        }

        // The densest count is a ladder rung on every width (#369): between two rungs (17,
        // between 16 and 19) it added a last step that changed the tiles by a few pixels.
        {
            const QSet<int> rungs{2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 14, 16, 19, 22, 24};
            for (double usable = 200; usable <= 7600; usable += 7) {
                for (const bool dense : {false, true}) {
                    const Metrics m = computeMetrics(dense, usable, 7680, 1.0, 1.0);
                    QVERIFY2(rungs.contains(m.maxColumns),
                             qPrintable(QString("max columns %1 at %2 px").arg(m.maxColumns).arg(usable)));
                    QVERIFY(m.columns <= m.maxColumns && m.minColumns <= m.maxColumns);
                    // Stepping out from Auto ends exactly on that rung.
                    int cur = m.columns;
                    while (const int next = steppedColumns(cur, -1, m.minColumns, m.maxColumns, m.columns)) {
                        QVERIFY(next > cur);
                        cur = next;
                    }
                    QCOMPARE(cur, m.maxColumns);
                }
            }
        }

        // Adaptive chrome tiers & gap tighten cleanly as tiles shrink.
        {
            const Metrics large = computeMetrics(false, 1000, 1920, 1.0, zoomForColumns(false, 3, 1000, 1920, 1.0));
            const Metrics compact = computeMetrics(false, 1000, 1920, 1.0, zoomForColumns(false, 11, 1000, 1920, 1.0));
            const Metrics dense = computeMetrics(true, 1000, 1920, 1.0, zoomForColumns(true, 18, 1000, 1920, 1.0));
            QCOMPARE(large.chromeTier, 2);
            QCOMPARE(compact.chromeTier, 1);
            QCOMPARE(dense.chromeTier, 0);
            QVERIFY(dense.tileGap < large.tileGap);
            QVERIFY(dense.tileRadius <= large.tileRadius);
        }

        // Quantized decode buckets stay bounded [96..512] and decode at native sharpness.
        QCOMPARE(decodeBucketForPixels(64), 96);
        QCOMPARE(decodeBucketForPixels(162), 160);
        QCOMPARE(decodeBucketForPixels(170), 208);
        QCOMPARE(decodeBucketForPixels(204), 208);
        QCOMPARE(decodeBucketForPixels(324), 320);
        QCOMPARE(decodeBucketForPixels(960), 512);

        // Compressed Months & Years card sizing adapts to viewport width and resolution.
        {
            const MonthCardMetrics mNarrow = computeMonthCards(520, 1920, 1.0);
            const MonthCardMetrics mWide = computeMonthCards(1800, 2560, 1.5);
            QVERIFY(mWide.columns > mNarrow.columns);
            QVERIFY(mWide.cardHeight > 152);

            const YearCardMetrics yNarrow = computeYearCards(700);
            const YearCardMetrics yWide = computeYearCards(1400);
            QCOMPARE(yNarrow.columns, 1);
            QCOMPARE(yWide.columns, 2);
            QVERIFY(yWide.cardHeight >= 210 && yWide.cardHeight <= 310);
        }

        // Independent Days / All Photos zoom memory persists across restarts in settings.ini.
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            chitra::Backend::Options opts = backendOptions(dir);
            FakeFilePicker picker;
            {
                chitra::Backend b(opts, &picker);
                QCOMPARE(b.daysTileZoom(), 1.0);
                QCOMPARE(b.allTileZoom(), 1.0);
                b.setDaysTileZoom(1.45);
                b.setAllTileZoom(0.65);
                QVERIFY(std::abs(b.daysTileZoom() - 1.45) < 1e-4);
                QVERIFY(std::abs(b.allTileZoom() - 0.65) < 1e-4);
                // The write happens in the background while the app runs, not only at exit:
                // a later change is saved too.
                const QString ini = QDir(opts.dataDir).filePath(QStringLiteral("settings.ini"));
                const auto saved = [&ini](const char *key) {
                    return QSettings(ini, QSettings::IniFormat).value(QLatin1String(key), -1.0).toDouble();
                };
                QTRY_VERIFY(std::abs(saved("ui/days_tile_zoom") - 1.45) < 1e-4);
                QTRY_VERIFY(std::abs(saved("ui/all_tile_zoom") - 0.65) < 1e-4);
                b.setDaysTileZoom(1.5);
                QTRY_VERIFY(std::abs(saved("ui/days_tile_zoom") - 1.5) < 1e-4);
                b.setDaysTileZoom(1.45);
            }
            {
                chitra::Backend b(opts, &picker);
                QVERIFY(std::abs(b.daysTileZoom() - 1.45) < 1e-4);
                QVERIFY(std::abs(b.allTileZoom() - 0.65) < 1e-4);
                // Resetting Days leaves All Photos untouched.
                b.resetTileZoom(QStringLiteral("days"));
                QCOMPARE(b.daysTileZoom(), 1.0);
                QVERIFY(std::abs(b.allTileZoom() - 0.65) < 1e-4);
                // Invalid values clamp safely.
                b.setAllTileZoom(99.0);
                QCOMPARE(b.allTileZoom(), kMaxTileZoom);
                b.setAllTileZoom(-5.0);
                QCOMPARE(b.allTileZoom(), 1.0);
            }
        }
    }

};

int main(int argc, char *argv[]) {
    chitra::GuiApplication app(argc, argv);
    app.setAttribute(Qt::AA_Use96Dpi, true);
    ChitraTests tc;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&tc, argc, argv);
}
#include "chitra_tests.moc"
