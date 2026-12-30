#include "benchprobe.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QGuiApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QWindow>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>

#include <dlfcn.h>
#include <execinfo.h>
#include <malloc.h>
#include <signal.h>
#include <sqlite3.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "backend.h"
#include "cachemanager.h"
#include "catalogdb.h"
#include "guiwatchdog.h"
#include "searchcontroller.h"
#include "syncbridge.h"
#include "thumbimageprovider.h"

// Qt's hook table for tools such as GammaRay (QtCore/private/qhooks_p.h), declared
// here so the bench needs no private headers. Slot 3 is QHooks::AddQObject.
QT_BEGIN_NAMESPACE
extern quintptr Q_CORE_EXPORT qtHookData[];
QT_END_NAMESPACE

namespace chitra::bench {

namespace {

// Deterministic work counters (installEarly). Atomic: SQLite runs on worker threads too.
std::atomic<qint64> g_guiObjects{0};
std::atomic<qint64> g_sqlStatements{0};
std::atomic<qint64> g_previewLookups{0}; // not in g_sqlStatements
std::atomic<bool> g_countersInstalled{false};
thread_local bool t_guiThread = false;
using AddQObjectHook = void (*)(QObject *);
AddQObjectHook g_previousAddHook = nullptr;
constexpr int kHookDataVersion = 0;
constexpr int kHookDataSize = 1;
constexpr int kHookAddQObject = 3;

void countObject(QObject *object) {
    if (t_guiThread)
        g_guiObjects.fetch_add(1, std::memory_order_relaxed);
    if (g_previousAddHook)
        g_previousAddHook(object);
}

// A tile asks for its preview only once its thumbnail is 180 ms late, so these lookups follow
// the machine's speed, not the code: counted apart (#863).
bool isPreviewLookup(sqlite3_stmt *stmt, const char *sql) {
    // Only CatalogDb::lookupCacheRelPath: other statements about previews are work to gate.
    if (!std::strstr(sql, "SELECT rel_path FROM cache_entries WHERE cache_key = ?1 AND tier = ?2"))
        return false;
    char *bound = sqlite3_expanded_sql(stmt);
    const bool preview = bound && std::strstr(bound, "'preview'");
    sqlite3_free(bound);
    return preview;
}

int countStatement(unsigned, void *, void *stmt, void *sql) {
    const bool preview = isPreviewLookup(static_cast<sqlite3_stmt *>(stmt), static_cast<const char *>(sql));
    (preview ? g_previewLookups : g_sqlStatements).fetch_add(1, std::memory_order_relaxed);
    return 0;
}

int traceConnection(sqlite3 *db, const char **, const void *) {
    sqlite3_trace_v2(db, SQLITE_TRACE_STMT, countStatement, nullptr);
    return SQLITE_OK;
}

// A crashed bench run otherwise leaves only "exited -11". Print the crashing thread
// and each frame as module+offset (symbolize with addr2line -f -e <module> <offset>),
// then die with the same signal. Bench runs only (installEarly).
void onCrash(int sig) {
    char thread[17] = {};
    prctl(PR_GET_NAME, thread, 0, 0, 0);
    dprintf(STDERR_FILENO, "chitra: bench run crashed with signal %d in thread '%s'\n", sig, thread);
    void *frames[64];
    const int n = backtrace(frames, 64);
    for (int i = 0; i < n; ++i) {
        Dl_info info{};
        if (dladdr(frames[i], &info) && info.dli_fname)
            dprintf(STDERR_FILENO, "  #%d %s+0x%lx %s\n", i, info.dli_fname,
                    static_cast<unsigned long>(static_cast<char *>(frames[i]) - static_cast<char *>(info.dli_fbase)),
                    info.dli_sname ? info.dli_sname : "");
        else
            dprintf(STDERR_FILENO, "  #%d %p\n", i, frames[i]);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

struct Counters {
    qint64 qobjects = 0;
    qint64 sql = 0;
    qint64 atNs = 0;
    qint64 previews = 0;
};

qint64 nowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return qint64(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

double ms(qint64 ns) { return double(ns) / 1e6; }

QJsonObject distribution(QVector<double> values) {
    if (values.isEmpty())
        return QJsonObject{{QStringLiteral("count"), 0}};
    std::sort(values.begin(), values.end());
    // Nearest-rank percentile: always a value that was actually measured.
    auto pct = [&values](double p) {
        const int rank = qBound(1, int(std::ceil(p / 100.0 * values.size())), int(values.size()));
        return values[rank - 1];
    };
    double sum = 0;
    for (double v : values)
        sum += v;
    return QJsonObject{
        {QStringLiteral("count"), int(values.size())},
        {QStringLiteral("p50"), pct(50)},
        {QStringLiteral("p95"), pct(95)},
        {QStringLiteral("p99"), pct(99)},
        {QStringLiteral("max"), values.last()},
        {QStringLiteral("mean"), sum / values.size()},
    };
}

QQuickItem *findItem(QQuickItem *from, const QString &name) {
    if (!from)
        return nullptr;
    for (QQuickItem *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (QQuickItem *hit = findItem(child, name))
            return hit;
    }
    return nullptr;
}

// QQuickImage::Status without the private header.
constexpr int kImageReady = 1;
constexpr int kImageError = 3;

void scanThumbs(QQuickItem *item, QQuickItem *grid, const QRectF &viewport, int *total, int *done, int *errors) {
    for (QQuickItem *child : item->childItems()) {
        if (!child->isVisible())
            continue;
        if (child->inherits("QQuickImage")
            && child->property("source").toUrl().toString().startsWith(QLatin1String("image://chitra/thumb/"))) {
            const QRectF r = child->mapRectToItem(grid, QRectF(0, 0, child->width(), child->height()));
            if (r.intersects(viewport)) {
                ++*total;
                const int status = child->property("status").toInt();
                if (status == kImageReady || status == kImageError)
                    ++*done;
                if (status == kImageError)
                    ++*errors;
            }
        }
        scanThumbs(child, grid, viewport, total, done, errors);
    }
}

// Read with stdio, not QFile: a QFile is a QObject, and the stage checkpoints call this
// on the GUI thread, where it would add one to the next stage's object count.
QJsonObject procStatusKb(const QStringList &keys) {
    QJsonObject out;
    FILE *f = std::fopen("/proc/self/status", "r");
    if (!f)
        return out;
    char buf[256];
    while (std::fgets(buf, sizeof buf, f)) {
        const QByteArray line(buf);
        const int colon = line.indexOf(':');
        if (colon < 0)
            continue;
        const QString key = QString::fromLatin1(line.left(colon));
        if (keys.contains(key))
            out.insert(key, line.mid(colon + 1).trimmed().split(' ').value(0).toDouble() / 1024.0); // kB -> MB
    }
    std::fclose(f);
    return out;
}

// Where the resident memory sits, from /proc/self/smaps: the main malloc heap,
// other anonymous mappings (thread arenas, large allocations, thread stacks),
// shared libraries and other mapped files. Values in MB.
QJsonObject smapsBreakdown() {
    QFile f(QStringLiteral("/proc/self/smaps"));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    struct Bucket { double rssKb = 0; double anonKb = 0; int maps = 0; };
    QHash<QString, Bucket> buckets;
    QString current;
    for (const QByteArray &line : f.readAll().split('\n')) {
        if (line.isEmpty())
            continue;
        // Mapping header: "start-end perms offset dev inode [path]".
        // Field lines start with a capitalised key ("Rss:"); headers with a hex address.
        const int dash = line.indexOf('-');
        if (QByteArray("0123456789abcdef").contains(line.at(0)) && dash > 0 && dash < line.indexOf(' ')) {
            const QList<QByteArray> parts = line.simplified().split(' ');
            const QString path = parts.size() >= 6 ? QString::fromUtf8(parts.mid(5).join(' ')) : QString();
            const QList<QByteArray> range = parts.value(0).split('-');
            const qint64 sizeKb = (range.value(1).toLongLong(nullptr, 16) - range.value(0).toLongLong(nullptr, 16)) / 1024;
            if (path == QLatin1String("[heap]"))
                current = QStringLiteral("heap_brk");
            else if (path == QLatin1String("[stack]"))
                current = QStringLiteral("main_stack");
            else if (path.startsWith(QLatin1Char('[')))
                current = QStringLiteral("kernel_special");
            else if (path.isEmpty())
                current = sizeKb >= 60 * 1024 ? QStringLiteral("anon_large_maps") : QStringLiteral("anon_small_maps");
            else if (path.contains(QLatin1String(".so")))
                current = QStringLiteral("shared_libraries");
            else if (path.startsWith(QLatin1String("/memfd:")) || path.startsWith(QLatin1String("/dev/")))
                current = QStringLiteral("shm_dev");
            else
                current = QStringLiteral("other_files");
            buckets[current].maps += 1;
            continue;
        }
        if (current.isEmpty())
            continue;
        if (line.startsWith("Rss:"))
            buckets[current].rssKb += line.mid(4).trimmed().split(' ').value(0).toDouble();
        else if (line.startsWith("Anonymous:"))
            buckets[current].anonKb += line.mid(10).trimmed().split(' ').value(0).toDouble();
    }
    QJsonObject out;
    for (auto it = buckets.cbegin(); it != buckets.cend(); ++it)
        out.insert(it.key(), QJsonObject{{QStringLiteral("rss"), it->rssKb / 1024.0},
                                         {QStringLiteral("anon"), it->anonKb / 1024.0},
                                         {QStringLiteral("maps"), it->maps}});
    return out;
}

// glibc's view of the malloc heap across all arenas, in MB: what is in use,
// what is free but still held, and what is mmapped for large blocks.
QJsonObject mallocStats() {
    const struct mallinfo2 mi = mallinfo2();
    auto mb = [](size_t v) { return double(v) / (1024.0 * 1024.0); };
    return QJsonObject{
        {QStringLiteral("arena_brk_mb"), mb(mi.arena)},
        {QStringLiteral("mmapped_blocks_mb"), mb(mi.hblkhd)},
        {QStringLiteral("mmapped_blocks"), qint64(mi.hblks)},
        {QStringLiteral("in_use_mb"), mb(mi.uordblks)},
        {QStringLiteral("free_held_mb"), mb(mi.fordblks)},
        {QStringLiteral("top_releasable_mb"), mb(mi.keepcost)},
    };
}

// Decoded images currently held by visible QML Image items (width x height x 4).
void sumImageItems(QQuickItem *item, int *count, double *bytes) {
    for (QQuickItem *child : item->childItems()) {
        if (child->inherits("QQuickImage") && child->property("status").toInt() == kImageReady) {
            const qreal w = child->property("implicitWidth").toReal();
            const qreal h = child->property("implicitHeight").toReal();
            ++*count;
            *bytes += w * h * 4.0;
        }
        sumImageItems(child, count, bytes);
    }
}

QJsonArray loadedModules() {
    QSet<QString> paths;
    QFile f(QStringLiteral("/proc/self/maps"));
    if (f.open(QIODevice::ReadOnly)) {
        for (const QByteArray &line : f.readAll().split('\n')) {
            const int slash = line.indexOf('/');
            if (slash < 0)
                continue;
            const QString path = QString::fromUtf8(line.mid(slash)).trimmed();
            const QString base = path.section(QLatin1Char('/'), -1);
            if (base.endsWith(QLatin1String(".so")) || base.contains(QLatin1String(".so.")))
                paths.insert(path);
        }
    }
    QStringList sorted(paths.begin(), paths.end());
    sorted.sort();
    return QJsonArray::fromStringList(sorted);
}

struct CpuSnapshot {
    qint64 wallNs = 0;
    qint64 cpuUs = 0;
    QHash<QString, qint64> switchesByThread; // tid -> voluntary + involuntary context switches
};

CpuSnapshot cpuSnapshot() {
    CpuSnapshot s;
    // RUSAGE_SELF covers every thread, including ones that exited meanwhile.
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    s.wallNs = nowNs();
    s.cpuUs = qint64(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000LL + ru.ru_utime.tv_usec + ru.ru_stime.tv_usec;
    const QDir tasks(QStringLiteral("/proc/self/task"));
    for (const QString &tid : tasks.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        QFile f(tasks.filePath(tid + QStringLiteral("/status")));
        if (!f.open(QIODevice::ReadOnly))
            continue;
        qint64 switches = 0;
        for (const QByteArray &line : f.readAll().split('\n')) {
            if (line.startsWith("voluntary_ctxt_switches:") || line.startsWith("nonvoluntary_ctxt_switches:"))
                switches += line.mid(line.indexOf(':') + 1).trimmed().toLongLong();
        }
        s.switchesByThread.insert(tid, switches);
    }
    return s;
}

int threadCount() {
    return int(QDir(QStringLiteral("/proc/self/task")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size());
}

QJsonArray childProcesses() {
    QJsonArray out;
    const QByteArray self = QByteArray::number(qint64(getpid()));
    for (const QString &pid : QDir(QStringLiteral("/proc")).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (!pid.front().isDigit())
            continue;
        QFile f(QStringLiteral("/proc/%1/stat").arg(pid));
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QByteArray stat = f.readAll();
        // pid (comm) state ppid ...; comm may contain spaces, so parse after the last ')'.
        const QList<QByteArray> rest = stat.mid(stat.lastIndexOf(')') + 2).split(' ');
        if (rest.value(1) == self)
            out.append(QString::fromUtf8(stat.mid(stat.indexOf('(') + 1, stat.lastIndexOf(')') - stat.indexOf('(') - 1)));
    }
    return out;
}

// The QObjects alive now, by class: the QObject and item trees under `roots`. AddQObject
// can't tell, as it runs in QObject's own constructor, before the object has its class. Objects
// in neither tree (without a parent) are missed, and one created and deleted within a stage
// never shows.
QJsonObject liveObjects(const QList<QObject *> &roots) {
    static const QRegularExpression generated(QStringLiteral("_QML(TYPE)?_\\d+"));
    QHash<const QMetaObject *, int> byMeta;
    QSet<const QObject *> seen;
    QList<QObject *> todo = roots;
    while (!todo.isEmpty()) {
        QObject *object = todo.takeLast();
        if (!object || seen.contains(object))
            continue;
        seen.insert(object);
        ++byMeta[object->metaObject()];
        todo += object->children();
        if (auto *window = qobject_cast<QQuickWindow *>(object))
            todo << window->contentItem();
        if (auto *item = qobject_cast<QQuickItem *>(object)) {
            for (QQuickItem *child : item->childItems())
                todo << child;
        }
    }
    QHash<QString, int> byClass;
    for (auto it = byMeta.cbegin(); it != byMeta.cend(); ++it)
        byClass[QString::fromLatin1(it.key()->className()).remove(generated)] += it.value();
    QJsonObject classes;
    for (auto it = byClass.cbegin(); it != byClass.cend(); ++it)
        classes.insert(it.key(), it.value());
    return QJsonObject{{QStringLiteral("total"), int(seen.size())}, {QStringLiteral("by_class"), classes}};
}

// Whether the viewer's cache keeps photos of these sizes when the viewer fills a 4K screen:
// the real image provider, on a throwaway catalog. A photo is decoded to cover the viewer, so
// one of another shape comes out bigger than the screen.
QJsonObject displayCacheAdmission() {
    constexpr QSize viewer(3840, 2160);
    QJsonArray photos;
    QTemporaryDir dir;
    CatalogDb db(dir.filePath(QStringLiteral("catalog.db")));
    if (!dir.isValid() || !db.open())
        return {};
    CacheManager cache(&db, dir.filePath(QStringLiteral("cache")));
    for (const QSize &size : {QSize(2048, 1536), QSize(2880, 2160), QSize(4032, 3024), QSize(3840, 2160)}) {
        const QString id = QStringLiteral("%1x%2").arg(size.width()).arg(size.height());
        const QByteArray sql = QStringLiteral(
            "INSERT OR IGNORE INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud');"
            "INSERT INTO masters (source_id, master_id, filename, width, height) VALUES ('icloud', '%1', '%1.jpg', %2, %3);"
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day) "
            "VALUES ('icloud', '%1', 'PrimarySync', '%1', 1, 20260101);").arg(id).arg(size.width()).arg(size.height()).toUtf8();
        QImage image(size, QImage::Format_RGB32);
        image.fill(Qt::darkCyan);
        QByteArray jpeg;
        QBuffer buffer(&jpeg);
        if (sqlite3_exec(db.handle(), sql.constData(), nullptr, nullptr, nullptr) != SQLITE_OK
            || !buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "JPEG")
            || cache.storeBytes(QStringLiteral("icloud|") + id, CacheTier::Display, QStringLiteral("jpg"), jpeg).isEmpty())
            return {};
        ThumbImageProvider provider(&db, &cache, {}, {});
        const std::unique_ptr<QQuickImageResponse> response(
            provider.requestImageResponse(QStringLiteral("display/icloud%7C") + id, viewer));
        QEventLoop wait;
        QObject::connect(response.get(), &QQuickImageResponse::finished, &wait, &QEventLoop::quit);
        QTimer::singleShot(10000, &wait, &QEventLoop::quit);
        wait.exec();
        const std::unique_ptr<QQuickTextureFactory> pixels(response->textureFactory());
        const QSize decoded = pixels ? pixels->textureSize() : QSize();
        photos.append(QJsonObject{
            {QStringLiteral("photo"), id},
            {QStringLiteral("decoded"), QStringLiteral("%1x%2").arg(decoded.width()).arg(decoded.height())},
            {QStringLiteral("decoded_mb"), pixels ? double(pixels->textureByteCount()) / (1024.0 * 1024.0) : 0.0},
            {QStringLiteral("kept"), provider.displayCacheBytes() > 0},
        });
    }
    return QJsonObject{
        {QStringLiteral("viewer"), QStringLiteral("%1x%2").arg(viewer.width()).arg(viewer.height())},
        {QStringLiteral("largest_kept_mb"), double(ThumbImageProvider::kDisplayBudgetBytes) / 2 / (1024.0 * 1024.0)},
        {QStringLiteral("photos"), photos},
    };
}

class Probe : public QObject {
    Q_OBJECT
public:
    // mode: "startup", "full", "details" (full + per-class objects and report-only checks),
    // or "zoom" (startup + dense-grid zoom steps only, for fast local profiling).
    Probe(QQmlEngine *engine, QQuickWindow *window, Backend *backend, const QString &mode, QString outPath)
        : QObject(window), m_engine(engine), m_window(window), m_backend(backend),
          m_full(mode == QLatin1String("full") || mode == QLatin1String("details")),
          m_details(mode == QLatin1String("details")),
          m_zoomOnly(mode == QLatin1String("zoom")), m_outPath(std::move(outPath)) {
        m_installNs = nowNs();
        bool ok = false;
        m_t0Ns = qEnvironmentVariable("CHITRA_BENCH_T0_NS").toLongLong(&ok);
        if (!ok || m_t0Ns <= 0 || m_t0Ns > m_installNs)
            m_t0Ns = 0;
        m_idleMs = qEnvironmentVariableIsSet("CHITRA_BENCH_IDLE_MS") ? qEnvironmentVariableIntValue("CHITRA_BENCH_IDLE_MS") : 30000;

        // One timer, made here: a single shot per check would add QObjects to the viewer's count.
        m_readAheadPoll.setSingleShot(true);
        m_readAheadPoll.setInterval(5);
        connect(&m_readAheadPoll, &QTimer::timeout, this, &Probe::nextViewerStep);

        m_gridArea = findItem(window->contentItem(), QStringLiteral("gridArea"));
        m_grid = findItem(window->contentItem(), QStringLiteral("gridList"));
        m_viewerImage = findItem(window->contentItem(), QStringLiteral("viewerImage"));

        connect(window, &QQuickWindow::afterAnimating, this, [this] {
            QMutexLocker lock(&m_mutex);
            m_pendingStartNs = nowNs();
        }, Qt::DirectConnection);
        // Runs with the GUI thread blocked (threaded render loop) or on it, so reading items is safe.
        connect(window, &QQuickWindow::beforeSynchronizing, this, &Probe::onBeforeSync, Qt::DirectConnection);
        connect(window, &QQuickWindow::frameSwapped, this, &Probe::onFrameSwapped, Qt::DirectConnection);

        PhotoRowModel *model = backend->rowModel();
        // Layout recompute: from the column change starting (or a reset) to columnsChanged.
        connect(model, &QAbstractItemModel::modelAboutToBeReset, this, [this] { m_resetStartNs = nowNs(); });
        connect(model, &PhotoRowModel::columnsAboutToChange, this, [this] { m_resetStartNs = nowNs(); });
        connect(model, &PhotoRowModel::columnsChanged, this, [this] {
            if (m_resetStartNs > 0) {
                const double elapsed = ms(nowNs() - m_resetStartNs);
                if (m_stage == Stage::Layout)
                    m_layoutMs.push_back(elapsed);
                else if (m_stage == Stage::Zoom)
                    m_zoomSetColsMs = elapsed;
            }
            m_resetStartNs = 0;
        });
        if (m_grid)
            connect(m_grid, SIGNAL(movingChanged()), this, SLOT(onMovingChanged()));

        // Never let a stuck scenario hang CI.
        const int timeoutS = qEnvironmentVariableIsSet("CHITRA_BENCH_TIMEOUT_S")
            ? qEnvironmentVariableIntValue("CHITRA_BENCH_TIMEOUT_S") : (m_full ? 240 : 60);
        QTimer::singleShot(timeoutS * 1000, this, [this] { fail(QStringLiteral("timed out in stage %1").arg(int(m_stage))); });
    }

private slots:
    void onMovingChanged() {
        if (m_stage == Stage::Fling && m_grid && !m_grid->property("moving").toBool())
            QTimer::singleShot(150, this, &Probe::nextFlick);
    }

private:
    enum class Stage { Startup, Settle, Fling, Scroll, Albums, Viewer, Layout, Steady, Search, Arrival, Zoom, Idle, Done };
    enum class StepKind { Open, Next, Prev };

    struct Frame {
        qint64 startNs = 0;
        qint64 swapNs = 0;
        bool gridReady = false;
        int thumbErrors = 0; // of the visible thumbnails, when gridReady
        bool viewerReady = false;
        bool viewerError = false;
        int flick = 0; // 1-based flick the list was moving in, 0 when still
    };

    // Work counters at the end of each stage; the report gives per-stage differences.
    void checkpoint(const char *stage) {
        if (g_countersInstalled.load())
            m_checkpoints.push_back({QString::fromLatin1(stage),
                                     Counters{g_guiObjects.load(std::memory_order_relaxed),
                                              g_sqlStatements.load(std::memory_order_relaxed), nowNs(),
                                              g_previewLookups.load(std::memory_order_relaxed)}});
        memoryCheckpoint(stage);
        if (m_details)
            m_liveObjects.insert(QString::fromLatin1(stage), liveObjects({m_window, m_engine, m_backend, qApp}));
    }

    // RSS, peak RSS and malloc's view at the end of each stage, so a stage that grows
    // the heap (or leaves freed memory held in it) shows where it happened.
    void memoryCheckpoint(const char *stage) {
        QJsonObject at = procStatusKb({QStringLiteral("VmRSS"), QStringLiteral("VmHWM")});
        at.insert(QStringLiteral("malloc"), mallocStats());
        m_stageMemory.insert(QString::fromLatin1(stage), at);
    }

    void onBeforeSync() {
        const qint64 now = nowNs();
        bool gridReady = false;
        int total = 0, done = 0, errors = 0;
        if (m_wantGrid.loadAcquire() && m_grid) {
            scanThumbs(m_grid, m_grid, QRectF(0, 0, m_grid->width(), m_grid->height()), &total, &done, &errors);
            gridReady = total > 0 && done == total;
        }
        const int flickTag = m_flickTag.loadAcquire();
        const int flick = (flickTag > 0 && m_grid && m_grid->property("moving").toBool()) ? flickTag : 0;
        QMutexLocker lock(&m_mutex);
        bool viewerReady = false, viewerError = false;
        if (!m_wantViewerUrl.isEmpty() && m_viewerImage
            && m_viewerImage->property("source").toUrl() == m_wantViewerUrl) {
            const int status = m_viewerImage->property("status").toInt();
            viewerReady = status == kImageReady;
            viewerError = status == kImageError;
        }
        m_syncFrame = Frame{m_pendingStartNs > 0 ? m_pendingStartNs : now, 0, gridReady, errors, viewerReady, viewerError, flick};
        m_pendingStartNs = 0;
        if (gridReady) {
            m_visibleThumbs = total;
            m_visibleThumbErrors = errors;
        }
    }

    void onFrameSwapped() {
        {
            QMutexLocker lock(&m_mutex);
            Frame f = m_syncFrame;
            f.swapNs = nowNs();
            if (f.startNs == 0)
                f.startNs = f.swapNs;
            m_frames.push_back(f);
            m_syncFrame = Frame{};
        }
        QMetaObject::invokeMethod(this, &Probe::onFrame, Qt::QueuedConnection);
    }

    // GUI thread: advance the scenario on whatever frames arrived.
    void onFrame() {
        QVector<Frame> fresh;
        {
            QMutexLocker lock(&m_mutex);
            fresh = m_frames.mid(m_consumed);
            m_consumed = m_frames.size();
        }
        for (const Frame &f : fresh) {
            if (m_firstFrameNs == 0)
                m_firstFrameNs = f.swapNs;
            if (m_stage == Stage::Startup && f.gridReady) {
                m_firstGridFrameNs = f.swapNs;
                m_wantGrid.storeRelease(0);
                m_stage = Stage::Settle;
                checkpoint("startup");
                // QML keeps loading some imports asynchronously right after the first
                // frame, so list modules once startup has settled.
                QTimer::singleShot(1000, this, [this] {
                    m_startupModules = loadedModules();
                    m_startupThreads = threadCount();
                    checkpoint("settle");
                    if (m_full)
                        startFling();
                    else if (m_zoomOnly)
                        startZoom();
                    else
                        finish();
                });
            } else if (m_stage == Stage::Scroll && m_scrollStartNs > 0 && f.swapNs > m_scrollStartNs && f.gridReady) {
                m_scrollReadyMs.push_back(ms(f.swapNs - m_scrollStartNs));
                m_scrollStartNs = 0;
                m_wantGrid.storeRelease(0);
                QTimer::singleShot(150, this, &Probe::nextScrollSample);
            } else if (m_stage == Stage::Albums && m_albumStartNs > 0 && f.swapNs > m_albumStartNs && f.gridReady
                       && albumViewSettled()) {
                (m_albumStepIsOpen ? m_albumOpenMs : m_albumCloseMs).push_back(ms(f.swapNs - m_albumStartNs));
                m_albumStartNs = 0;
                m_wantGrid.storeRelease(0);
                QTimer::singleShot(150, this, &Probe::nextAlbumStep);
            } else if (m_stage == Stage::Viewer && m_stepStartNs > 0 && f.swapNs > m_stepStartNs
                       && (f.viewerReady || f.viewerError)) {
                const double latency = ms(f.swapNs - m_stepStartNs);
                if (f.viewerError)
                    ++m_viewerErrors;
                else if (m_stepKind == StepKind::Open)
                    m_viewerOpenMs = latency;
                else
                    (m_stepKind == StepKind::Next ? m_viewerNextMs : m_viewerPrevMs).push_back(latency);
                m_stepStartNs = 0;
                QTimer::singleShot(120, this, &Probe::nextViewerStep);
            } else if (m_stage == Stage::Search && m_searchStartNs > 0 && m_searchShownNs > 0
                       && f.startNs > m_searchShownNs && f.gridReady) {
                m_searchMs.push_back(ms(f.swapNs - m_searchStartNs));
                m_searchStartNs = 0;
                m_wantGrid.storeRelease(0);
                QTimer::singleShot(200, this, &Probe::nextSearch);
            } else if (m_stage == Stage::Arrival && m_arrivalStartNs > 0 && f.startNs > m_arrivalStartNs
                       && f.gridReady && f.thumbErrors == 0) {
                m_arrivalReadyMs.push_back(ms(f.swapNs - m_arrivalStartNs));
                m_arrivalObjects.push_back(double(g_guiObjects.load(std::memory_order_relaxed) - m_arrivalBefore.qobjects));
                m_arrivalSql.push_back(double(g_sqlStatements.load(std::memory_order_relaxed) - m_arrivalBefore.sql));
                m_arrivalStartNs = 0;
                m_wantGrid.storeRelease(0);
                QTimer::singleShot(300, this, &Probe::nextArrival);
            } else if (m_stage == Stage::Zoom && m_zoomStepStartNs > 0 && f.startNs > m_zoomStepStartNs) {
                const double toFrame = ms(f.swapNs - m_zoomStepStartNs);
                const qint64 qobjs = g_guiObjects.load(std::memory_order_relaxed) - m_zoomBefore.qobjects;
                const qint64 sql = g_sqlStatements.load(std::memory_order_relaxed) - m_zoomBefore.sql;
                recordZoomStep(toFrame, qobjs, sql);
                m_zoomStepStartNs = 0;
                // Wait past the 165 ms settle animation before the next step.
                QTimer::singleShot(260, this, &Probe::nextZoomStep);
            }
        }
    }

    // Fling: kinetic flicks through the real ListView, like a trackpad fling.
    void startFling() {
        m_memory.insert(QStringLiteral("after_startup"), procStatusKb({QStringLiteral("VmRSS")}));
        if (!m_grid)
            return fail(QStringLiteral("gridList not found"));
        m_stage = Stage::Fling;
        GuiWatchdog::resetStalls();
        GuiWatchdog::setStage(QStringLiteral("fling"));
#ifdef CHITRA_GUI_WATCHDOG
        // Debug/test hook so bench tests can verify stall detection end-to-end.
        if (qEnvironmentVariableIsSet("CHITRA_BENCH_TEST_STALL_MS")) {
            bool ok = false;
            const int stallMs = qEnvironmentVariableIntValue("CHITRA_BENCH_TEST_STALL_MS", &ok);
            if (ok && stallMs > 0)
                QThread::msleep(static_cast<unsigned long>(stallMs));
        }
#endif
        m_flingStartContentY = m_grid->property("contentY").toDouble();
        {
            QMutexLocker lock(&m_mutex);
            m_flingFrameBegin = m_frames.size();
        }
        nextFlick();
    }

    void nextFlick() {
        if (m_stage != Stage::Fling)
            return;
        // Down four times, back up twice, at the ListView's top fling speed.
        static const int pattern[] = {-1, -1, -1, -1, 1, 1};
        if (m_flickIndex >= int(sizeof(pattern) / sizeof(pattern[0]))) {
            {
                QMutexLocker lock(&m_mutex);
                m_flingFrameEnd = m_frames.size();
            }
            m_flickTag.storeRelease(0);
            m_flingTravel = m_grid->property("contentY").toDouble() - m_flingStartContentY;
            memoryCheckpoint("fling");
            m_stage = Stage::Scroll;
            GuiWatchdog::setStage(QStringLiteral("scroll"));
            QTimer::singleShot(500, this, &Probe::nextScrollSample);
            return;
        }
        const qreal v = pattern[m_flickIndex++] * m_grid->property("maximumFlickVelocity").toReal();
        m_flickTag.storeRelease(m_flickIndex);
        QMetaObject::invokeMethod(m_grid, "flick", Q_ARG(qreal, 0), Q_ARG(qreal, v));
        const int flick = m_flickIndex;
        // If the flick didn't start (already at an end) or never settles, move on.
        QTimer::singleShot(8000, this, [this, flick] {
            if (m_stage == Stage::Fling && m_flickIndex == flick)
                nextFlick();
        });
        if (!m_grid->property("moving").toBool())
            QTimer::singleShot(150, this, &Probe::nextFlick);
    }

    // Scroll: spin the mouse wheel into a part of the library not on screen and
    // time from the last wheel step to the first frame where every visible tile
    // shows its thumbnail. The decoded-image cache is dropped first, so each
    // sample reads thumbnails from the disk cache: the "scrolled to photos that
    // are cached but not in memory" case. Five quick steps, like a fast spin, so
    // requests for the rows passed over are queued (and must be cancelled) too.
    void nextScrollSample() {
        if (m_stage != Stage::Scroll)
            return;
        constexpr int kSamples = 8;
        const int rows = m_backend->rowModel()->rowCount();
        const int maxRow = qEnvironmentVariableIsSet("CHITRA_BENCH_SCROLL_MAX_ROW")
            ? qMin(rows, qEnvironmentVariableIntValue("CHITRA_BENCH_SCROLL_MAX_ROW")) : rows;
        if (m_scrollSample >= kSamples || !m_grid || maxRow < 40) {
            checkpoint("browse");
            m_stage = Stage::Albums;
            GuiWatchdog::setStage(QStringLiteral("albums"));
            QTimer::singleShot(300, this, &Probe::nextAlbumStep);
            return;
        }
        const int sample = m_scrollSample++;
        // Alternate between the newer and older half so no sample lands on rows a
        // previous one decoded; the start row is reached first, untimed.
        const double frac = (sample % 2 == 0 ? 0.1 : 0.55) + 0.05 * (sample / 2);
        const int row = qBound(0, int(frac * maxRow), maxRow - 1);
        QMetaObject::invokeMethod(m_grid, "positionViewAtIndex", Q_ARG(int, row), Q_ARG(int, 1 /* Center */));
        m_backend->releaseMemory();
        auto step = std::make_shared<std::function<void(int)>>();
        *step = [this, step, sample](int left) {
            if (m_stage != Stage::Scroll)
                return;
            const double y = m_grid->property("contentY").toDouble();
            m_grid->setProperty("contentY", y + 600.0);
            if (left > 1) {
                QTimer::singleShot(40, this, [step, left] { (*step)(left - 1); });
                return;
            }
            m_scrollStartNs = nowNs();
            m_wantGrid.storeRelease(1);
            m_window->update();
            QTimer::singleShot(5000, this, [this, sample] {
                if (m_stage == Stage::Scroll && m_scrollSample == sample + 1 && m_scrollStartNs > 0) {
                    ++m_scrollTimeouts;
                    m_scrollStartNs = 0;
                    m_wantGrid.storeRelease(0);
                    nextScrollSample();
                }
            });
        };
        QTimer::singleShot(200, this, [step] { (*step)(5); });
    }

    // Albums: open albums from the sidebar list and go back to the library, each
    // timed from the call to the first frame with the album's (or library's)
    // visible thumbnails drawn. Then cycle the album sort order, timing the call
    // and the next frame (the sidebar list is rebuilt).
    bool albumViewSettled() const {
        if (m_backend->rowModel()->rowCount() <= 0)
            return false;
        return m_albumStepIsOpen ? m_backend->activeAlbumId() == m_albumWant
                                 : m_backend->activeView() == QLatin1String("all");
    }

    void nextAlbumStep() {
        if (m_stage != Stage::Albums)
            return;
        if (m_albumIds.isEmpty() && m_albumStep == 0) {
            // The three largest albums (the slow ones), the smallest, and the largest shared album.
            struct Candidate { QString sourceId, albumId; int count; };
            auto candidates = [](const QVariantList &list) {
                QVector<Candidate> out;
                for (const QVariant &v : list) {
                    const QVariantMap m = v.toMap();
                    const int count = m.value(QStringLiteral("itemCount")).toInt();
                    if (m.value(QStringLiteral("kind")).toString() != QLatin1String("folder") && count > 0)
                        out.push_back({m.value(QStringLiteral("sourceId")).toString(),
                                       m.value(QStringLiteral("albumId")).toString(), count});
                }
                std::stable_sort(out.begin(), out.end(), [](const Candidate &a, const Candidate &b) { return a.count > b.count; });
                return out;
            };
            const QVector<Candidate> user = candidates(m_backend->userAlbums());
            const QVector<Candidate> shared = candidates(m_backend->sharedAlbums());
            m_albumCount = int(user.size() + shared.size());
            for (int i = 0; i < qMin(3, int(user.size())); ++i)
                m_albumIds.push_back({user[i].sourceId, user[i].albumId});
            if (user.size() > 3)
                m_albumIds.push_back({user.last().sourceId, user.last().albumId});
            if (!shared.isEmpty())
                m_albumIds.push_back({shared.first().sourceId, shared.first().albumId});
        }
        const int step = m_albumStep++;
        const int opens = int(m_albumIds.size());
        if (step < 2 * opens) {
            m_albumStepIsOpen = step % 2 == 0;
            const auto &album = m_albumIds.at(step / 2);
            m_albumWant = album.second;
            m_backend->releaseMemory();
            m_albumStartNs = nowNs();
            m_wantGrid.storeRelease(1);
            if (m_albumStepIsOpen)
                m_backend->openAlbum(album.first, album.second);
            else
                m_backend->setView(QStringLiteral("all"));
            m_albumCallMs.push_back(ms(nowNs() - m_albumStartNs));
            m_window->update();
            QTimer::singleShot(5000, this, [this, step] {
                if (m_stage == Stage::Albums && m_albumStep == step + 1 && m_albumStartNs > 0) {
                    ++m_albumTimeouts;
                    m_albumStartNs = 0;
                    m_wantGrid.storeRelease(0);
                    nextAlbumStep();
                }
            });
            return;
        }
        // Sort: every order twice round, back to the one the run started with.
        static const char *const orders[] = {"count", "name_asc", "name_desc", "custom", "recent"};
        const int sortStep = step - 2 * opens;
        if (opens > 0 && sortStep < 10) {
            if (sortStep == 0)
                checkpoint("album_open");
            const qint64 t0 = nowNs();
            m_backend->setAlbumSortOrder(QString::fromLatin1(orders[sortStep % 5]));
            m_albumSortMs.push_back(ms(nowNs() - t0));
            QTimer::singleShot(100, this, &Probe::nextAlbumStep);
            return;
        }
        if (opens == 0)
            checkpoint("album_open");
        startViewer();
    }

    // Once the library the albums stage went back to has read its last row, so none of that
    // reload's statements land in the viewer's count (#379).
    void startViewer() {
        const PhotoRowModel *rows = m_backend->rowModel();
        if (rows->totalAssets() > 0 && !rows->isLoaded(rows->totalAssets() - 1)) {
            QTimer::singleShot(5, this, &Probe::startViewer);
            return;
        }
        checkpoint("album_sort");
        m_stage = Stage::Viewer;
        GuiWatchdog::setStage(QStringLiteral("viewer"));
        QTimer::singleShot(500, this, &Probe::nextViewerStep);
    }

    // Viewer: open the newest photo, step forward 20 times and back 20 times.
    // Each step is timed from the call to the first frame showing the new
    // display image. The pause between steps lets the viewer read the next one
    // ahead (F1.2), as stepping at a reading pace does; back steps find theirs
    // still in memory. However slow the machine, it lasts until that read is done: a step
    // that overtakes it looks its photo up again, so the statement count would follow the
    // machine's load (#379).
    void nextViewerStep() {
        if (m_stage != Stage::Viewer)
            return;
        if (m_backend->viewerReadAheadPending()) {
            m_readAheadPoll.start();
            return;
        }
        constexpr int kSteps = 20;
        const int step = m_viewerStep++;
        if (step > 2 * kSteps) {
            m_backend->closeViewer();
            checkpoint("viewer");
            m_stage = Stage::Layout;
            GuiWatchdog::setStage(QStringLiteral("layout"));
            QTimer::singleShot(500, this, &Probe::nextResize);
            return;
        }
        m_stepKind = step == 0 ? StepKind::Open : step <= kSteps ? StepKind::Next : StepKind::Prev;
        m_stepStartNs = nowNs();
        if (m_stepKind == StepKind::Open)
            m_backend->openViewer(0);
        else
            m_backend->stepViewer(m_stepKind == StepKind::Next ? 1 : -1);
        {
            QMutexLocker lock(&m_mutex);
            m_wantViewerUrl = QUrl(m_backend->viewerAsset().value(QStringLiteral("displayUrl")).toString());
        }
        m_window->update();
        QTimer::singleShot(5000, this, [this, step] {
            if (m_stage == Stage::Viewer && m_viewerStep == step + 1 && m_stepStartNs > 0) {
                ++m_viewerErrors;
                m_stepStartNs = 0;
                nextViewerStep();
            }
        });
    }

    // Layout: resize the window so the grid's column count changes, timing the
    // model's layout change (PhotoRowModel::setColumns) and the resize to the next frame.
    void nextResize() {
        if (m_stage != Stage::Layout)
            return;
        static const QSize sizes[] = {{1440, 900}, {960, 740}, {1700, 1000}, {1300, 800}, {800, 600}, {1120, 740}};
        if (m_resizeIndex > 0 && m_resizeCallNs > 0) {
            QMutexLocker lock(&m_mutex);
            for (const Frame &f : std::as_const(m_frames)) {
                if (f.startNs > m_resizeCallNs) { // the photos stretch at once; the columns follow at rest
                    m_resizeFrameMs.push_back(ms(f.swapNs - m_resizeCallNs));
                    break;
                }
            }
        }
        if (m_resizeIndex >= int(sizeof(sizes) / sizeof(sizes[0]))) {
            checkpoint("layout");
            m_stage = Stage::Steady;
            QTimer::singleShot(2000, this, &Probe::startIdle);
            return;
        }
        m_resizeCallNs = nowNs();
        m_window->resize(sizes[m_resizeIndex++]);
        QTimer::singleShot(600, this, &Probe::nextResize);
    }

    // Search: a year or a month, typed and entered, timed to the first frame with the photos
    // found. Words need the index worker and its model, which a bench run doesn't have.
    void startSearch() {
        m_stage = Stage::Search;
        connect(m_backend->search(), &SearchController::resultChanged, this, [this] { m_searchShownNs = nowNs(); });
        nextSearch();
    }

    void nextSearch() {
        if (m_stage != Stage::Search)
            return;
        if (m_backend->activeView() == QLatin1String("search")) {
            m_backend->setView(QStringLiteral("all"));
            QTimer::singleShot(500, this, &Probe::nextSearch); // the library reads its rows again
            return;
        }
        static const char *const queries[] = {"2024", "March 2023", "2021", "July 2020", "2018", "October 2017", "2016", "May 2022"};
        const int sample = m_searchSample++;
        if (sample >= int(std::size(queries))) {
            m_stage = Stage::Arrival;
            nextArrival();
            return;
        }
        m_backend->releaseMemory();
        m_searchShownNs = 0;
        m_searchStartNs = nowNs();
        m_wantGrid.storeRelease(1);
        m_backend->search()->run(QString::fromLatin1(queries[sample]));
        QTimer::singleShot(5000, this, [this, sample] {
            if (m_stage == Stage::Search && m_searchSample == sample + 1 && m_searchStartNs > 0) {
                ++m_searchTimeouts;
                m_searchStartNs = 0;
                m_wantGrid.storeRelease(0);
                nextSearch();
            }
        });
    }

    // Arrival: a first sync. The grid shows rows whose thumbnails aren't cached, then all of them
    // arrive at once, announced as the sidecar's asset_ready lines are. Timed to the first
    // frame with every visible one drawn. Without a sidecar the tiles were told that nothing can
    // come, so each asks again when its thumbnail does, as after an offline spell.
    void nextArrival() {
        if (m_stage != Stage::Arrival)
            return;
        constexpr int kSamples = 4;
        constexpr int kRows = 20; // more than the window shows
        const PhotoRowModel *model = m_backend->rowModel();
        const int sample = m_arrivalSample++;
        const int first = model->rowCount() * (sample + 1) / (kSamples + 2);
        if (sample >= kSamples || !m_grid || model->rowCount() < kSamples * 3 * kRows) {
            startZoom();
            return;
        }
        struct Arrived {
            LightAsset asset;
            QString key, relPath;
        };
        auto arriving = std::make_shared<QList<Arrived>>();
        auto db = std::make_shared<CatalogDb>(m_backend->database()->dbPath());
        if (!db->open())
            return fail(QStringLiteral("arrival: can't open the catalog"));
        for (int r = first; r < first + kRows; ++r) {
            const PhotoRowModel::GridRow row = model->rowAt(r);
            for (int i = row.startIndex; !row.isHeader && i < row.startIndex + row.count; ++i) {
                const LightAsset asset = model->assetDetail(i);
                for (const QString &key : CacheManager::lookupKeys(asset, CacheTier::Thumb)) {
                    const QString rel = db->lookupCacheRelPath(key, CacheTier::Thumb);
                    if (!rel.isEmpty() && db->removeCacheEntry(key, CacheTier::Thumb, rel))
                        arriving->push_back({asset, key, rel});
                }
            }
        }
        m_backend->releaseMemory();
        QMetaObject::invokeMethod(m_grid, "positionViewAtIndex", Q_ARG(int, first), Q_ARG(int, 0 /* Beginning */));
        QTimer::singleShot(1000, this, [this, arriving, db, sample] {
            const QString root = m_backend->cacheManager()->cacheRoot();
            for (const Arrived &a : std::as_const(*arriving)) // the sidecar's part, before it says so
                db->recordCacheEntry(a.key, CacheTier::Thumb, a.relPath, 1, QDateTime::currentMSecsSinceEpoch());
            m_arrivalBefore = Counters{g_guiObjects.load(std::memory_order_relaxed),
                                       g_sqlStatements.load(std::memory_order_relaxed), 0};
            m_arrivalStartNs = nowNs();
            m_wantGrid.storeRelease(1);
            for (const Arrived &a : std::as_const(*arriving))
                emit m_backend->icloudSource()->assetReady(a.asset.sourceId, a.asset.assetId, CacheTier::Thumb,
                                                           QDir(root).filePath(a.relPath));
            m_arrivalCallMs.push_back(ms(nowNs() - m_arrivalStartNs));
            m_arrivalThumbs.push_back(double(arriving->size()));
            m_window->update();
            QTimer::singleShot(5000, this, [this, sample] {
                if (m_stage == Stage::Arrival && m_arrivalSample == sample + 1 && m_arrivalStartNs > 0) {
                    ++m_arrivalTimeouts;
                    m_arrivalStartNs = 0;
                    m_wantGrid.storeRelease(0);
                    nextArrival();
                }
            });
        });
    }

    // Dense-grid zoom steps (#375): time the synchronous GUI-thread stall of stepZoom(),
    // PhotoRowModel::setColumns(), and the wait to the first frame at 5, 10, and the densest
    // column rung in All Photos (at 1120x740, ~820 px grid -> max 16 columns) and dense Days.
    struct ZoomPlan {
        const char *bucket;
        bool dense;
        int startCols; // 0 = densest rung below maxColumns
        int dir;       // -1 zoom out (more cols), +1 zoom in (fewer cols)
        bool trimBefore;
    };

    void startZoom() {
        if (!m_gridArea || !m_grid) {
            if (!m_zoomOnly)
                m_displayCache = displayCacheAdmission();
            finish();
            return;
        }
        m_savedZoomState = true;
        m_gridArea->setProperty("coverSupported", false); // or a step waits for a frame before it lays out
        m_savedGranularity = m_backend->gridGranularity();
        m_savedDaysZoom = m_backend->daysTileZoom();
        m_savedAllZoom = m_backend->allTileZoom();
        m_stage = Stage::Zoom;
        m_window->resize(1120, 740);
        m_zoomIndex = 0;
        QTimer::singleShot(300, this, &Probe::prepareZoomStep);
    }

    void restoreZoomSettings() {
        if (!m_savedZoomState)
            return;
        m_savedZoomState = false;
        m_backend->setDaysTileZoom(m_savedDaysZoom);
        m_backend->setAllTileZoom(m_savedAllZoom);
        m_backend->setGridGranularity(m_savedGranularity);
    }

    static const QVector<ZoomPlan> &zoomPlans() {
        static const QVector<ZoomPlan> kPlans = {
            // 5 columns (All Photos): step out (5->6) and back in (6->5), twice.
            {"cols_5", true, 5, -1, true},
            {"cols_5", true, 6, +1, false},
            {"cols_5", true, 5, -1, false},
            {"cols_5", true, 6, +1, false},
            // 10 columns (All Photos): step out (10->12) and back in (12->10), cold then warm.
            {"cols_10", true, 10, -1, true},
            {"cols_10", true, 12, +1, false},
            {"cols_10", true, 10, -1, false},
            {"cols_10", true, 12, +1, false},
            // Densest columns (All Photos, 14->16 and 16->14 at 1120x740): cold then warm.
            {"cols_densest", true, 0, -1, true},
            {"cols_densest", true, -1, +1, false},
            {"cols_densest", true, 0, -1, false},
            {"cols_densest", true, -1, +1, false},
            // Densest Days view (with day headers): cold then warm.
            {"days_densest", false, 0, -1, true},
            {"days_densest", false, -1, +1, false},
            {"days_densest", false, 0, -1, false},
            {"days_densest", false, -1, +1, false},
        };
        return kPlans;
    }

    void prepareZoomStep() {
        if (m_stage != Stage::Zoom)
            return;
        const auto &plans = zoomPlans();
        if (m_zoomIndex >= plans.size()) {
            restoreZoomSettings();
            if (!m_zoomOnly)
                m_displayCache = displayCacheAdmission();
            finish();
            return;
        }
        const ZoomPlan &p = plans[m_zoomIndex];
        const QString wantGran = p.dense ? QStringLiteral("all") : QStringLiteral("days");
        if (m_backend->gridGranularity() != wantGran)
            m_backend->setGridGranularity(wantGran);

        const double usable = m_gridArea->property("usableWidth").toDouble();
        const int maxCols = m_gridArea->property("maxColumns").toInt();
        const int minCols = m_gridArea->property("minColumns").toInt();
        const int autoCols = m_gridArea->property("autoColumns").toInt();
        const double screenW = m_window->screen() ? m_window->screen()->size().width() : 1920.0;
        const double dpr = m_window->devicePixelRatio();
        int targetCols = p.startCols;
        if (targetCols == 0)
            targetCols = m_backend->steppedGridColumns(maxCols, +1, minCols, maxCols, autoCols);
        else if (targetCols == -1)
            targetCols = maxCols;
        const double z = m_backend->zoomForGridColumns(p.dense, targetCols, usable, screenW, dpr);
        if (p.dense)
            m_backend->setAllTileZoom(z);
        else
            m_backend->setDaysTileZoom(z);
        if (p.trimBefore)
            m_backend->rowModel()->trimTileSlots();

        // Position in the middle of the library so every row is full and we are off atYBeginning.
        const int rows = m_backend->rowModel()->rowCount();
        if (rows > 40)
            QMetaObject::invokeMethod(m_grid, "positionViewAtIndex", Q_ARG(int, rows / 3), Q_ARG(int, 1));

        // Let thumbnails decode into RAM and settle before timing the zoom step.
        QTimer::singleShot(350, this, &Probe::runZoomStep);
    }

    void runZoomStep() {
        if (m_stage != Stage::Zoom)
            return;
        const ZoomPlan &p = zoomPlans()[m_zoomIndex];
        m_zoomFromCols = m_backend->rowModel()->columns();
        m_zoomSetColsMs = 0.0;
        m_zoomBefore = Counters{g_guiObjects.load(std::memory_order_relaxed),
                                g_sqlStatements.load(std::memory_order_relaxed), 0};
        m_zoomStepStartNs = nowNs();
        QMetaObject::invokeMethod(m_gridArea, "stepZoom",
                                  Q_ARG(QVariant, p.dir), Q_ARG(QVariant, -1),
                                  Q_ARG(QVariant, -1), Q_ARG(QVariant, false));
        m_zoomCallMs = ms(nowNs() - m_zoomStepStartNs);
        m_zoomToCols = m_backend->rowModel()->columns();
        m_window->update();
        const int idx = m_zoomIndex;
        QTimer::singleShot(5000, this, [this, idx] {
            if (m_stage == Stage::Zoom && m_zoomIndex == idx && m_zoomStepStartNs > 0) {
                ++m_zoomTimeouts;
                m_zoomStepStartNs = 0;
                nextZoomStep();
            }
        });
    }

    void recordZoomStep(double toFrameMs, qint64 qobjs, qint64 sql) {
        const ZoomPlan &p = zoomPlans()[m_zoomIndex];
        const QString bucket = QString::fromLatin1(p.bucket);
        m_zoomSteps.append(QJsonObject{
            {QStringLiteral("bucket"), bucket},
            {QStringLiteral("view"), p.dense ? QStringLiteral("all") : QStringLiteral("days")},
            {QStringLiteral("from_cols"), m_zoomFromCols},
            {QStringLiteral("to_cols"), m_zoomToCols},
            {QStringLiteral("cold_slots"), p.trimBefore},
            {QStringLiteral("call_ms"), m_zoomCallMs},
            {QStringLiteral("set_columns_ms"), m_zoomSetColsMs},
            {QStringLiteral("to_frame_ms"), toFrameMs},
            {QStringLiteral("qobjects"), double(qobjs)},
            {QStringLiteral("sql_statements"), double(sql)},
        });
        auto &agg = m_zoomBuckets[bucket];
        agg.callMs.push_back(m_zoomCallMs);
        agg.setColsMs.push_back(m_zoomSetColsMs);
        agg.toFrameMs.push_back(toFrameMs);
        agg.qobjects.push_back(double(qobjs));
        if (bucket == QLatin1String("cols_densest") && p.dir == -1 && m_zoomDenseLiveObjects.isEmpty())
            m_zoomDenseLiveObjects = liveObjects({m_window, m_engine, m_backend, qApp});
    }

    void nextZoomStep() {
        if (m_stage != Stage::Zoom)
            return;
        ++m_zoomIndex;
        prepareZoomStep();
    }

    // Idle: the window loses focus, then is hidden. Each window just waits;
    // CPU time and context switches show any timers or polling left running.
    void startIdle() {
        m_memory.insert(QStringLiteral("steady"),
                        procStatusKb({QStringLiteral("VmRSS"), QStringLiteral("RssAnon"), QStringLiteral("RssFile"),
                                      QStringLiteral("RssShmem"), QStringLiteral("VmHWM")}));
        // A breakdown of the steady RSS for F0.8 work; read after the gated numbers above.
        {
            int images = 0;
            double imageBytes = 0;
            sumImageItems(m_window->contentItem(), &images, &imageBytes);
            QJsonObject breakdown{
                {QStringLiteral("smaps_mb"), smapsBreakdown()},
                {QStringLiteral("malloc"), mallocStats()},
                {QStringLiteral("decoded_image_cache_mb"), double(m_backend->decodedImageCacheBytes()) / (1024.0 * 1024.0)},
                {QStringLiteral("decoded_thumbnail_budget_mb"), double(m_backend->decodedThumbnailBudget()) / (1024.0 * 1024.0)},
                {QStringLiteral("ready_image_items"), images},
                {QStringLiteral("ready_image_items_mb"), imageBytes / (1024.0 * 1024.0)},
                {QStringLiteral("threads"), threadCount()},
                {QStringLiteral("stages"), m_stageMemory},
            };
            if (qEnvironmentVariableIsSet("CHITRA_BENCH_TRIM_PROBE")) {
                malloc_trim(0);
                breakdown.insert(QStringLiteral("after_malloc_trim"),
                                 procStatusKb({QStringLiteral("VmRSS"), QStringLiteral("RssAnon")}));
                breakdown.insert(QStringLiteral("malloc_after_trim"), mallocStats());
            }
            m_memory.insert(QStringLiteral("steady_breakdown"), breakdown);
        }
        if (m_details) {
            startSearch();
            return;
        }
        if (m_idleMs <= 0) {
            finish(); // alternating base/head rounds measure idle separately
            return;
        }
        m_stage = Stage::Idle;
        GuiWatchdog::setStage(QStringLiteral("idle"));
        m_decoy = new QWindow();
        m_decoy->setGeometry(0, 0, 1, 1);
        m_decoy->show();
        m_decoy->requestActivate();
        QTimer::singleShot(300, this, [this] {
            const bool active = m_window->isActive();
            measureIdle(QStringLiteral("unfocused"), active, [this] {
                m_window->hide();
                QTimer::singleShot(300, this, [this] {
                    measureIdle(QStringLiteral("hidden"), m_window->isActive(), [this] {
                        // After the hidden window let go of decoded images (F0.8c).
                        m_memory.insert(QStringLiteral("after_hidden"),
                                        procStatusKb({QStringLiteral("VmRSS"), QStringLiteral("RssAnon")}));
                        finish();
                    });
                });
            });
        });
    }

    void measureIdle(const QString &name, bool windowActive, std::function<void()> next) {
        const CpuSnapshot before = cpuSnapshot();
        QTimer::singleShot(m_idleMs, this, [this, name, windowActive, before, next = std::move(next)] {
            const CpuSnapshot after = cpuSnapshot();
            const double wallS = double(after.wallNs - before.wallNs) / 1e9;
            // Wakeups of threads alive for the whole window: a timer or poller shows up
            // here, while thread-pool workers retiring after 30 s idle don't.
            qint64 switches = 0;
            int exited = 0;
            for (auto it = before.switchesByThread.cbegin(); it != before.switchesByThread.cend(); ++it) {
                if (after.switchesByThread.contains(it.key()))
                    switches += after.switchesByThread.value(it.key()) - it.value();
                else
                    ++exited;
            }
            m_idle.insert(name, QJsonObject{
                {QStringLiteral("seconds"), wallS},
                {QStringLiteral("cpu_percent"), double(after.cpuUs - before.cpuUs) / 1e4 / wallS},
                {QStringLiteral("context_switches"), double(switches)},
                {QStringLiteral("threads_exited"), exited},
                {QStringLiteral("window_active"), windowActive},
                {QStringLiteral("threads"), threadCount()},
            });
            next();
        });
    }

    QJsonObject report() const {
        QMutexLocker lock(&m_mutex);
        QJsonObject startup{
            {QStringLiteral("launcher_clock"), m_t0Ns > 0},
            {QStringLiteral("qml_loaded_ms"), m_t0Ns > 0 ? ms(m_installNs - m_t0Ns) : 0.0},
            {QStringLiteral("first_frame_ms"), m_firstFrameNs > 0 ? ms(m_firstFrameNs - (m_t0Ns > 0 ? m_t0Ns : m_installNs)) : -1.0},
            {QStringLiteral("first_grid_frame_ms"), m_firstGridFrameNs > 0 ? ms(m_firstGridFrameNs - (m_t0Ns > 0 ? m_t0Ns : m_installNs)) : -1.0},
            {QStringLiteral("visible_thumbs"), m_visibleThumbs},
            {QStringLiteral("visible_thumb_errors"), m_visibleThumbErrors},
            {QStringLiteral("threads"), m_startupThreads},
        };
        QJsonObject doc{
            {QStringLiteral("probe_version"), 1},
            {QStringLiteral("mode"), m_details ? QStringLiteral("details")
                                   : m_zoomOnly ? QStringLiteral("zoom")
                                   : m_full ? QStringLiteral("full") : QStringLiteral("startup")},
            {QStringLiteral("qt_version"), QString::fromLatin1(qVersion())},
            {QStringLiteral("platform"), QGuiApplication::platformName()},
            {QStringLiteral("scene_graph_backend"), QQuickWindow::sceneGraphBackend()},
            {QStringLiteral("graphics_api"), m_window->rendererInterface()
                 ? int(m_window->rendererInterface()->graphicsApi()) : -1},
            {QStringLiteral("device_pixel_ratio"), m_window->devicePixelRatio()},
            {QStringLiteral("assets"), m_backend->totalCount()},
            {QStringLiteral("grid_rows"), m_backend->rowModel()->rowCount()},
            {QStringLiteral("startup"), startup},
            {QStringLiteral("startup_modules"), m_startupModules},
            {QStringLiteral("child_processes"), childProcesses()},
        };
        QJsonArray watchdogStalls;
        for (const GuiStallRecord &rec : GuiWatchdog::stalls()) {
            QJsonArray bt;
            for (const QString &frame : rec.backtrace)
                bt.append(frame);
            watchdogStalls.append(QJsonObject{
                {QStringLiteral("stage"), rec.stage},
                {QStringLiteral("elapsed_ms"), rec.elapsedMs},
                {QStringLiteral("detected_at_ms"), rec.detectedAtMs},
                {QStringLiteral("backtrace"), bt},
            });
        }
        // QObjects created on the GUI thread and SQL statements run, per stage.
        QJsonObject counts;
        Counters previous{0, 0, m_t0Ns > 0 ? m_t0Ns : m_installNs};
        for (const auto &[stage, at] : m_checkpoints) {
            counts.insert(stage, QJsonObject{{QStringLiteral("qobjects"), double(at.qobjects - previous.qobjects)},
                                             {QStringLiteral("sql_statements"), double(at.sql - previous.sql)},
                                             {QStringLiteral("preview_lookups"), double(at.previews - previous.previews)},
                                             {QStringLiteral("elapsed_ms"), ms(at.atNs - previous.atNs)}});
            previous = at;
        }
        doc.insert(QStringLiteral("counts"), counts);
        doc.insert(QStringLiteral("watchdog"), QJsonObject{
            {QStringLiteral("enabled"), GuiWatchdog::isActive()},
            {QStringLiteral("threshold_ms"), GuiWatchdog::thresholdMs()},
            {QStringLiteral("stall_count"), GuiWatchdog::stallCount()},
            {QStringLiteral("stalls"), watchdogStalls},
        });
        if (!m_error.isEmpty())
            doc.insert(QStringLiteral("error"), m_error);
        if (!m_full) {
            if (m_zoomOnly)
                doc.insert(QStringLiteral("dense_zoom"), zoomReport());
            return doc;
        }

        QVector<double> intervals, costs;
        int overBudget = 0;
        const qint64 budgetNs = 1000000000LL / 60;
        // Only frames drawn while the list moves, and intervals within one flick,
        // so the pauses between flicks don't count as dropped frames.
        for (int i = m_flingFrameBegin; i < m_flingFrameEnd && i < m_frames.size(); ++i) {
            const Frame &f = m_frames[i];
            if (f.flick == 0)
                continue;
            costs.push_back(ms(f.swapNs - f.startNs));
            if (i > m_flingFrameBegin && m_frames[i - 1].flick == f.flick) {
                const qint64 dt = f.swapNs - m_frames[i - 1].swapNs;
                intervals.push_back(ms(dt));
                overBudget += dt > budgetNs * 3 / 2;
            }
        }
        doc.insert(QStringLiteral("fling"), QJsonObject{
            {QStringLiteral("flicks"), m_flickIndex},
            {QStringLiteral("max_flick_velocity"), m_grid ? m_grid->property("maximumFlickVelocity").toDouble() : 0.0},
            {QStringLiteral("travel_px"), m_flingTravel},
            {QStringLiteral("frame_interval_ms"), distribution(intervals)},
            {QStringLiteral("frame_cost_ms"), distribution(costs)},
            {QStringLiteral("frames_over_1_5x_60hz"), overBudget},
        });
        doc.insert(QStringLiteral("scroll"), QJsonObject{
            {QStringLiteral("thumbs_ready_ms"), distribution(m_scrollReadyMs)},
            {QStringLiteral("timeouts"), m_scrollTimeouts},
        });
        doc.insert(QStringLiteral("albums"), QJsonObject{
            {QStringLiteral("albums"), m_albumCount},
            {QStringLiteral("open_ms"), distribution(m_albumOpenMs)},
            {QStringLiteral("back_to_library_ms"), distribution(m_albumCloseMs)},
            {QStringLiteral("switch_call_ms"), distribution(m_albumCallMs)},
            {QStringLiteral("sort_call_ms"), distribution(m_albumSortMs)},
            {QStringLiteral("timeouts"), m_albumTimeouts},
        });
        doc.insert(QStringLiteral("viewer"), QJsonObject{
            {QStringLiteral("open_ms"), m_viewerOpenMs},
            {QStringLiteral("next_ms"), distribution(m_viewerNextMs)},
            {QStringLiteral("prev_ms"), distribution(m_viewerPrevMs)},
            {QStringLiteral("errors"), m_viewerErrors},
        });
        QJsonArray layoutSamples;
        for (double v : m_layoutMs)
            layoutSamples.append(v);
        doc.insert(QStringLiteral("layout"), QJsonObject{
            {QStringLiteral("recompute_ms"), distribution(m_layoutMs)},
            {QStringLiteral("recompute_samples_ms"), layoutSamples},
            {QStringLiteral("resize_to_frame_ms"), distribution(m_resizeFrameMs)},
        });
        doc.insert(QStringLiteral("memory_mb"), m_memory);
        doc.insert(QStringLiteral("idle"), m_idle);
        if (!m_details)
            return doc;
        doc.insert(QStringLiteral("live_objects"), m_liveObjects);
        doc.insert(QStringLiteral("search"), QJsonObject{
            {QStringLiteral("date_ms"), distribution(m_searchMs)},
            {QStringLiteral("timeouts"), m_searchTimeouts},
        });
        doc.insert(QStringLiteral("thumb_arrival"), QJsonObject{
            {QStringLiteral("thumbs"), distribution(m_arrivalThumbs)},
            {QStringLiteral("gui_thread_ms"), distribution(m_arrivalCallMs)},
            {QStringLiteral("all_drawn_ms"), distribution(m_arrivalReadyMs)},
            {QStringLiteral("qobjects"), distribution(m_arrivalObjects)},
            {QStringLiteral("sql_statements"), distribution(m_arrivalSql)},
            {QStringLiteral("timeouts"), m_arrivalTimeouts},
        });
        doc.insert(QStringLiteral("dense_zoom"), zoomReport());
        doc.insert(QStringLiteral("display_cache_4k"), m_displayCache);
        return doc;
    }

    QJsonObject zoomReport() const {
        QJsonObject buckets;
        for (auto it = m_zoomBuckets.cbegin(); it != m_zoomBuckets.cend(); ++it) {
            buckets.insert(it.key(), QJsonObject{
                {QStringLiteral("call_ms"), distribution(it->callMs)},
                {QStringLiteral("set_columns_ms"), distribution(it->setColsMs)},
                {QStringLiteral("to_frame_ms"), distribution(it->toFrameMs)},
                {QStringLiteral("qobjects"), distribution(it->qobjects)},
            });
        }
        QJsonObject out{
            {QStringLiteral("buckets"), buckets},
            {QStringLiteral("steps"), m_zoomSteps},
            {QStringLiteral("timeouts"), m_zoomTimeouts},
        };
        if (!m_zoomDenseLiveObjects.isEmpty())
            out.insert(QStringLiteral("dense_live_objects"), m_zoomDenseLiveObjects);
        return out;
    }

    void fail(const QString &why) {
        if (m_stage == Stage::Done)
            return;
        m_error = why;
        finish(3);
    }

    void finish(int code = 0) {
        if (m_stage == Stage::Done)
            return;
        restoreZoomSettings();
        m_stage = Stage::Done;
        const QByteArray json = QJsonDocument(report()).toJson(QJsonDocument::Indented);
        if (m_outPath.isEmpty()) {
            std::fwrite(json.constData(), 1, size_t(json.size()), stdout);
            std::fflush(stdout);
        } else {
            QFile out(m_outPath);
            if (!out.open(QIODevice::WriteOnly) || out.write(json) != json.size())
                code = 4;
        }
        delete m_decoy;
        m_decoy = nullptr;
        QCoreApplication::exit(code);
    }

    QQmlEngine *m_engine;
    QQuickWindow *m_window;
    Backend *m_backend;
    bool m_full;
    bool m_details;
    bool m_zoomOnly;
    QString m_outPath;
    QQuickItem *m_gridArea = nullptr;
    QQuickItem *m_grid = nullptr;
    QQuickItem *m_viewerImage = nullptr;
    QWindow *m_decoy = nullptr;
    Stage m_stage = Stage::Startup;
    QString m_error;
    qint64 m_t0Ns = 0;
    qint64 m_installNs = 0;
    int m_idleMs = 30000;

    mutable QMutex m_mutex; // frames are recorded on the render thread
    QVector<Frame> m_frames;
    Frame m_syncFrame;
    qint64 m_pendingStartNs = 0;
    QUrl m_wantViewerUrl;
    QAtomicInt m_wantGrid{1};
    QAtomicInt m_flickTag{0};
    int m_consumed = 0;

    qint64 m_firstFrameNs = 0;
    qint64 m_firstGridFrameNs = 0;
    int m_visibleThumbs = 0;
    int m_visibleThumbErrors = 0;
    int m_startupThreads = 0;
    QJsonArray m_startupModules;

    int m_flickIndex = 0;
    int m_flingFrameBegin = 0;
    int m_flingFrameEnd = 0;
    double m_flingStartContentY = 0;
    double m_flingTravel = 0;

    int m_scrollSample = 0;
    qint64 m_scrollStartNs = 0;
    QVector<double> m_scrollReadyMs;
    int m_scrollTimeouts = 0;

    QVector<QPair<QString, QString>> m_albumIds;
    int m_albumCount = 0;
    int m_albumStep = 0;
    bool m_albumStepIsOpen = true;
    QString m_albumWant;
    qint64 m_albumStartNs = 0;
    QVector<double> m_albumOpenMs;
    QVector<double> m_albumCloseMs;
    QVector<double> m_albumCallMs;
    QVector<double> m_albumSortMs;
    int m_albumTimeouts = 0;

    int m_viewerStep = 0;
    QTimer m_readAheadPoll;
    StepKind m_stepKind = StepKind::Open;
    qint64 m_stepStartNs = 0;
    double m_viewerOpenMs = -1;
    QVector<double> m_viewerNextMs;
    QVector<double> m_viewerPrevMs;
    int m_viewerErrors = 0;

    int m_resizeIndex = 0;
    qint64 m_resizeCallNs = 0;
    qint64 m_resetStartNs = 0;
    QVector<double> m_layoutMs;
    QVector<double> m_resizeFrameMs;

    int m_searchSample = 0;
    qint64 m_searchStartNs = 0;
    qint64 m_searchShownNs = 0;
    QVector<double> m_searchMs;
    int m_searchTimeouts = 0;

    int m_arrivalSample = 0;
    qint64 m_arrivalStartNs = 0;
    Counters m_arrivalBefore;
    QVector<double> m_arrivalThumbs;
    QVector<double> m_arrivalCallMs;
    QVector<double> m_arrivalReadyMs;
    QVector<double> m_arrivalObjects;
    QVector<double> m_arrivalSql;
    int m_arrivalTimeouts = 0;

    bool m_savedZoomState = false;
    QString m_savedGranularity;
    double m_savedDaysZoom = 1.0;
    double m_savedAllZoom = 1.0;
    int m_zoomIndex = 0;
    int m_zoomFromCols = 0;
    int m_zoomToCols = 0;
    qint64 m_zoomStepStartNs = 0;
    double m_zoomCallMs = 0.0;
    double m_zoomSetColsMs = 0.0;
    Counters m_zoomBefore;
    int m_zoomTimeouts = 0;
    struct ZoomBucket {
        QVector<double> callMs;
        QVector<double> setColsMs;
        QVector<double> toFrameMs;
        QVector<double> qobjects;
    };
    QHash<QString, ZoomBucket> m_zoomBuckets;
    QJsonArray m_zoomSteps;
    QJsonObject m_zoomDenseLiveObjects;

    QJsonObject m_liveObjects;
    QJsonObject m_displayCache;
    QJsonObject m_memory;
    QJsonObject m_stageMemory;
    QJsonObject m_idle;
    QVector<QPair<QString, Counters>> m_checkpoints;
};

} // namespace

void installEarly() {
    t_guiThread = true;
    void *warm[1];
    backtrace(warm, 1); // loads libgcc's unwinder now, not inside the signal handler
    for (int sig : {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL})
        signal(sig, onCrash);
    // Tools may chain on this hook; keep whatever was there.
    // Both or neither: a stage that reports zero objects must mean zero, not "not counted".
    if (qtHookData[kHookDataVersion] < 1 || qtHookData[kHookDataSize] <= quintptr(kHookAddQObject))
        return;
    if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(&traceConnection)) != SQLITE_OK)
        return;
    g_previousAddHook = reinterpret_cast<AddQObjectHook>(qtHookData[kHookAddQObject]);
    qtHookData[kHookAddQObject] = reinterpret_cast<quintptr>(&countObject);
    g_countersInstalled.store(true);
}

void install(QQmlApplicationEngine &engine, Backend &backend) {
    auto *window = engine.rootObjects().isEmpty() ? nullptr : qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
    if (!window) {
        std::fprintf(stderr, "chitra: CHITRA_BENCH set but no window to measure\n");
        QTimer::singleShot(0, qApp, [] { QCoreApplication::exit(3); });
        return;
    }
    new Probe(&engine, window, &backend, qEnvironmentVariable("CHITRA_BENCH"), qEnvironmentVariable("CHITRA_BENCH_OUT"));
}

} // namespace chitra::bench

#include "benchprobe.moc"
