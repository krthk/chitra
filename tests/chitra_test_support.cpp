// Core tests: shared definitions that must exist once in the executable.
#include "chitra_test_support.h"

#include "albumproposal.h"
#include "autoindex.h"
#include "thumbimageprovider.h"

namespace chitra_test {

// External non-inlined symbol so -rdynamic + dladdr reliably resolve it in Debug backtraces.
extern "C" __attribute__((noinline)) void chitraTestBlockingGuiOperation(unsigned long ms) {
    QThread::msleep(ms);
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

DownloadHarness::DownloadHarness() = default;

DownloadHarness::~DownloadHarness() {
    if (backend && provider)
        backend->detachImageProvider();
}

bool DownloadHarness::init(const QString &auth) {
    if (!QDir(dir.path()).mkpath("data") || !QDir(dir.path()).mkpath("cache"))
        return false;
    {
        chitra::CatalogDb db(dir.filePath("data/catalog.db"));
        if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0})
            || !db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}))
            return false;
        qint64 capture = 1760000010000LL;
        auto make = [&](const QString &source, const QString &id, const QString &file, bool video) {
            auto a = fixtures::asset(id, file, 20251009, capture--, video ? chitra::FlagVideo : chitra::FlagNone,
                                     source);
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
        if (!write(control(), "") || !write(dir.filePath("auth"), auth.toUtf8()))
            return false;
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSidecar(dir.path(), R"PY(
def act(cmd, *rest):
    if cmd == 'ready':
        source, asset, tier = rest
        ready(asset, tier, (here / 'pixel.png').read_bytes(), source)
    elif cmd == 'auth':
        auth(rest[0])
def auth_resume(msg):
    follow(act)
    state = (here / 'auth').read_text().strip()
    if state != 'resuming':
        auth(state)
def open_video(msg):
    asset = msg.get('asset_id')
    emit('video_stream_failed', request_id=msg.get('request_id'),
         source_id='icloud_shared' if asset.startswith('sh-') else 'icloud', asset_id=asset)
serve(log='commands', hello={'video_streaming': True}, auth_resume=auth_resume, open_video=open_video)
)PY");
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

std::unique_ptr<QQuickImageResponse> DownloadHarness::image(const QString &tier, const QString &key) {
    return std::unique_ptr<QQuickImageResponse>(provider->requestImageResponse(
        tier + "/" + QString::fromUtf8(QUrl::toPercentEncoding(key)), QSize(8, 8)));
}

void ProposalRig::propose() {
    backend->albumProposal()->propose("Trip", {"P1", "P2"}, {}, [this](const QString &json) {
        answers << QJsonDocument::fromJson(json.toUtf8()).object();
    });
}

QString AutoIndexed::state() const { return backend->autoIndex()->state(); }

bool AutoIndexed::sync() {
    QSignalSpy changed(backend.get(), &chitra::Backend::syncChanged);
    backend->refreshNow();
    if (!QTest::qWaitFor([&] { return changed.size() > 1 && backend->syncPhase() == "idle"; }, kWorkerMs))
        return false;
    return QTest::qWaitFor([&] { return !backend->autoIndex()->isBusy(); }, kWorkerMs);
}

} // namespace chitra_test
