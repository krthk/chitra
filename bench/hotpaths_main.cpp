// chitra_bench_hotpaths: hot paths run once each under callgrind (bin/bench --part
// static), so a pull request can be compared with its base by instruction count,
// which doesn't depend on how busy the CI runner is.
//
//   valgrind --tool=callgrind --instr-atstart=no --callgrind-out-file=OUT
//            chitra_bench_hotpaths --data-dir D --cache-dir C
//
// Loads the bench fixture into a real Backend (no window, no sidecar), waits until
// every row is loaded and the worker pools are idle, then for each hot path zeroes
// callgrind's counters, runs it, and dumps the counts as OUT.N tagged with its name.
// Outside valgrind (or built without valgrind's header) the client requests are
// no-ops; `--has-callgrind` says which, so bin/bench never trusts an empty count.
// Bench-only: not installed, not linked into chitra.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QThreadPool>
#include <QTimer>

#include <cstdio>

#if __has_include(<valgrind/callgrind.h>)
#include <valgrind/callgrind.h>
#define CHITRA_HAS_CALLGRIND 1
#else
#define CALLGRIND_START_INSTRUMENTATION
#define CALLGRIND_STOP_INSTRUMENTATION
#define CALLGRIND_ZERO_STATS
#define CALLGRIND_DUMP_STATS_AT(name) ((void)(name))
#define CHITRA_HAS_CALLGRIND 0
#endif

#include "backend.h"
#include "cachemanager.h"
#include "filepicker.h"
#include "photorowmodel.h"

namespace {

class NullFilePicker : public chitra::FilePicker {
public:
    using chitra::FilePicker::FilePicker;
    void pickDirectory(const QString &) override { emit cancelled(); }
    void saveFile(const QString &, const QString &) override { emit cancelled(); }
    void openFiles(const QString &) override { emit cancelled(); }
};

bool waitFor(const std::function<bool()> &done, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > timeoutMs)
            return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    return true;
}

// Let queued work finish so it isn't billed to the next hot path.
void drain() {
    for (int i = 0; i < 3; ++i) {
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
}

template <typename Fn>
void measure(const char *name, Fn &&fn) {
    drain();
    CALLGRIND_ZERO_STATS;
    fn();
    CALLGRIND_DUMP_STATS_AT(name);
    std::printf("ran %s\n", name);
}

} // namespace

int main(int argc, char *argv[]) {
    QGuiApplication app(argc, argv);
    const QStringList args = app.arguments();
    if (args.contains(QStringLiteral("--has-callgrind"))) {
        std::printf("%d\n", CHITRA_HAS_CALLGRIND);
        return 0;
    }
    const auto value = [&args](const char *flag) {
        const int i = int(args.indexOf(QString::fromLatin1(flag)));
        return i >= 0 && i + 1 < args.size() ? args.at(i + 1) : QString();
    };
    chitra::Backend::Options opts;
    opts.dataDir = value("--data-dir");
    opts.cacheDir = value("--cache-dir");
    opts.sessionDir = opts.dataDir + QStringLiteral("/session");
    // Without a config path the fixed cache limit bin/bench puts in the fixture's
    // settings.ini would be ignored, and a cache pass evicting the fixture's thumbnails
    // would run on the backend's pool during the measured hot paths. Kept beside the
    // fixture, so running this by hand never touches the user's own config.toml.
    opts.configPath = opts.dataDir + QStringLiteral("/config.toml");
    opts.autoStartICloud = false;
    if (opts.dataDir.isEmpty() || opts.cacheDir.isEmpty()
        || !QFileInfo::exists(opts.dataDir + QStringLiteral("/catalog.db"))) {
        std::fprintf(stderr, "usage: chitra_bench_hotpaths --data-dir D --cache-dir C | --has-callgrind\n");
        return 2;
    }

    chitra::Backend backend(opts, new NullFilePicker);
    chitra::PhotoRowModel *model = backend.rowModel();
    // Generous: valgrind runs this setup several times slower than native.
    if (!waitFor([&] { return backend.totalCount() > 0 && model->loadedCount() == backend.totalCount(); }, 300000)
        || !waitFor([&] { return backend.userAlbums().size() > 3; }, 60000)) {
        std::fprintf(stderr, "fixture did not load: %d of %d rows, %d albums\n", model->loadedCount(),
                     backend.totalCount(), int(backend.userAlbums().size()));
        return 3;
    }
    model->setColumns(6);
    drain();

    CALLGRIND_START_INSTRUMENTATION;

    // 300k layout recompute: the grid's column count changes on every window resize.
    measure("layout_recompute", [&] {
        for (int cols : {4, 7, 5, 9, 6})
            model->setColumns(cols);
    });

    // Album sort: every order once, back to the one the run started with.
    measure("album_sort", [&] {
        for (const char *order : {"name_asc", "name_desc", "custom", "recent", "count"})
            backend.setAlbumSortOrder(QString::fromLatin1(order));
    });

    // Viewer decode: the newest photos' cached display images at the bench window's size.
    QStringList displayPaths;
    for (int i = 0; displayPaths.size() < 4 && i < 40; ++i) {
        const chitra::LightAsset row = model->assetDetail(i);
        if (row.isVideo())
            continue;
        const auto stored = backend.database()->getAsset(row.sourceId, row.assetId);
        const chitra::LightAsset &a = stored ? *stored : row;
        const QString key = a.editedChecksum.isEmpty() ? a.compositeKey() : a.editedChecksum;
        const QString path = backend.cacheManager()->lookupPath(key, chitra::CacheTier::Display, false);
        if (!path.isEmpty())
            displayPaths.push_back(path);
    }
    if (displayPaths.size() < 4) {
        CALLGRIND_STOP_INSTRUMENTATION;
        std::fprintf(stderr, "only %d cached display images among the newest photos\n", int(displayPaths.size()));
        return 3;
    }
    bool decoded = true;
    measure("viewer_decode", [&] {
        for (const QString &path : std::as_const(displayPaths))
            decoded &= !chitra::CacheManager::decodeImage(path, QSize(1280, 800)).isNull();
    });

    CALLGRIND_STOP_INSTRUMENTATION;
    if (!decoded) {
        std::fprintf(stderr, "a display image failed to decode\n");
        return 3;
    }
    return 0;
}
