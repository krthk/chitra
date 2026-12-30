#include "thumbimageprovider.h"

#include <QAtomicInt>
#include <QFileInfo>

#include <cmath>
#include <QMetaObject>
#include <QPainter>
#include <QRunnable>
#include <QThread>
#include <QUrl>
#include <QUrlQuery>

#include <sqlite3.h>

#include "cachemanager.h"
#include "catalogdb.h"
#include "recorder.h"
#include "regiondecoder.h"

#include <algorithm>
#include <functional>

namespace chitra {

// Shared thread-safe cancel & metadata state so pool threads never dereference QQuickImageResponse.
struct ThumbImageProvider::ResponseState {
    QAtomicInt cancelled{0};
    QAtomicInt remoteWaiter{0};
    QSize requestedSize;
    // For a viewer image: the provider's count of emptied display caches (under its cache
    // lock), and that count when this image was asked for.
    const int *displayReleases = nullptr;
    int displayReleasesAsked = 0;
    // The live response, set for its whole lifetime. Qt's image reader thread owns and
    // deletes it, so other threads reach it only through postToResponse(), which holds
    // this lock: the response can't be destroyed between the check and the post (#64).
    QMutex responseLock;
    QObject *response = nullptr;
    // The recording's (recorder.h), only while it runs: when this was asked for (0: not
    // recorded), where it came from, how long decoding took. Set before the result is
    // posted to the response, so its thread reads them after.
    int64_t recAsked = 0;
    int64_t recDecode = 0;
    rec::ImageFrom recFrom = rec::ImageFrom::Disk;
    bool recRegion = false;
};

namespace {

QImage makePlaceholder(const QSize &size, bool isVideo) {
    const int w = size.width() > 0 ? qMin(size.width(), 256) : 160;
    const int h = size.height() > 0 ? qMin(size.height(), 256) : 160;
    QImage img(w, h, QImage::Format_ARGB32_Premultiplied);
    img.fill(QColor(36, 38, 44));
    if (isVideo) {
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(255, 255, 255, 180));
        const int r = qMin(w, h) / 6;
        QPolygon tri;
        tri << QPoint(w / 2 - r / 2, h / 2 - r)
            << QPoint(w / 2 - r / 2, h / 2 + r)
            << QPoint(w / 2 + r, h / 2);
        p.drawPolygon(tri);
    }
    return img;
}

// Preview URLs carry either a raw thumb checksum (?r=<checksum>) or the tile's
// thumbUrl (?r=image://chitra/thumb/<key>?r=<checksum>). Extract the inner checksum
// so previews resolve straight from the disk-path cache without a catalog row lookup.
QString extractPreviewChecksum(const QString &queryPart) {
    if (queryPart.isEmpty())
        return {};
    const QString raw = QUrlQuery(queryPart).queryItemValue(QStringLiteral("r"), QUrl::FullyDecoded);
    if (raw.isEmpty())
        return {};
    QString checksum;
    if (raw.startsWith(QLatin1String("image://"))) {
        const qsizetype qmark = raw.indexOf(QLatin1Char('?'));
        if (qmark < 0)
            return {};
        checksum = QUrlQuery(raw.mid(qmark + 1)).queryItemValue(QStringLiteral("r"), QUrl::FullyDecoded);
    } else if (!raw.contains(QLatin1String("://"))) {
        checksum = raw;
    }
    if (checksum.isEmpty() || checksum == QLatin1String("0"))
        return {};
    return checksum;
}

class AsyncPhotoResponse : public QQuickImageResponse {
    Q_OBJECT
public:
    AsyncPhotoResponse(QString sourceId, QString assetId, CacheTier tier,
                       std::shared_ptr<ThumbImageProvider::ResponseState> state,
                       ThumbImageProvider::CancelCallback cancelCb)
        : m_sourceId(std::move(sourceId)),
          m_assetId(std::move(assetId)),
          m_tier(tier),
          m_state(std::move(state)),
          m_cancelCb(std::move(cancelCb)) {
        QMutexLocker lock(&m_state->responseLock);
        m_state->response = this;
    }

    ~AsyncPhotoResponse() override {
        QMutexLocker lock(&m_state->responseLock);
        m_state->response = nullptr;
    }

    QQuickTextureFactory *textureFactory() const override {
        return m_image.isNull() ? nullptr : QQuickTextureFactory::textureFactoryForImage(m_image);
    }

    QString errorString() const override {
        return m_errorString;
    }

    void cancel() override {
        if (m_state->cancelled.testAndSetAcquire(0, 1)) {
            // Only forward cancellation to the sidecar if this response actually queued a
            // remote download, and scope cancellation strictly to m_tier.
            if (m_state->remoteWaiter.loadAcquire() != 0 && m_cancelCb)
                m_cancelCb(m_sourceId, m_assetId, m_tier);
            emit finished();
        }
    }

    // placeholder: img stands in for a file that couldn't be read or decoded.
    void deliver(QImage img, bool placeholder = false) {
        if (m_state->cancelled.loadAcquire() != 0)
            return;
        m_errorString.clear();
        m_image = std::move(img);
        if (m_state->recAsked)
            record(!placeholder, placeholder);
        emit finished();
    }

    void fail(const QString &reason) {
        if (m_state->cancelled.loadAcquire() != 0)
            return;
        if (m_state->recAsked)
            record(false);
        m_image = QImage();
        m_errorString = reason.isEmpty() ? QStringLiteral("Asset load failed") : reason;
        emit finished();
    }

private:
    // Viewer images always; thumbnails and previews only when slow, failed, a placeholder or
    // downloaded.
    void record(bool ok, bool placeholder = false) {
        const rec::ImageTier tier = m_state->recRegion          ? rec::ImageTier::Region
            : m_tier == CacheTier::Display ? rec::ImageTier::Display
            : m_tier == CacheTier::Preview ? rec::ImageTier::Preview
                                           : rec::ImageTier::Thumb;
        const int64_t asked = m_state->recAsked;
        if ((tier == rec::ImageTier::Thumb || tier == rec::ImageTier::Preview) && ok
            && m_state->recFrom != rec::ImageFrom::Download && rec::now() - asked < 30000000)
            return;
        rec::image(tier, m_state->recFrom, rec::intern(QString(m_sourceId + QLatin1Char('|') + m_assetId)), asked,
                   m_state->recDecode, ok ? m_image.width() : 0, ok ? m_image.height() : 0, ok, placeholder);
    }

    QString m_sourceId;
    QString m_assetId;
    CacheTier m_tier;
    std::shared_ptr<ThumbImageProvider::ResponseState> m_state;
    ThumbImageProvider::CancelCallback m_cancelCb;
    QImage m_image;
    QString m_errorString;
};

// Runs fn(response) on the response's own thread if the response still exists and
// wasn't cancelled. A QPointer is not enough: reading it on one thread while the owner
// deletes the object on another can hand postEvent() a dangling receiver (#64).
template <typename Fn>
void postToResponse(const std::shared_ptr<ThumbImageProvider::ResponseState> &state, Fn fn) {
    QMutexLocker lock(&state->responseLock);
    if (!state->response)
        return;
    // Posted events die with their receiver, so when this runs the response is alive.
    QMetaObject::invokeMethod(
        state->response,
        [state, fn = std::move(fn)]() mutable {
            if (state->cancelled.loadAcquire() == 0)
                fn(static_cast<AsyncPhotoResponse *>(state->response));
        },
        Qt::QueuedConnection);
}

class DecodeRunnable : public QRunnable {
public:
    DecodeRunnable(std::shared_ptr<ThumbImageProvider::ResponseState> state,
                   QString path,
                   QString memKey,
                   QMutex *memMutex,
                   QCache<QString, QImage> *memCache,
                   bool isVideo,
                   CacheManager *cache = nullptr,
                   const CatalogDb *reader = nullptr,
                   QString previewKey = QString(),
                   bool failOnDecodeError = false)
        : m_state(std::move(state)),
          m_path(std::move(path)),
          m_memKey(std::move(memKey)),
          m_memMutex(memMutex),
          m_memCache(memCache),
          m_isVideo(isVideo),
          m_cache(cache),
          m_reader(reader),
          m_previewKey(std::move(previewKey)),
          m_failOnDecodeError(failOnDecodeError) {
        setAutoDelete(true);
    }

    void run() override {
        if (m_state->cancelled.loadAcquire() != 0)
            return;

        const int64_t decodeStart = m_state->recAsked ? rec::now() : 0;
        QImage img = CacheManager::decodeImage(m_path, m_state->requestedSize);
        if (decodeStart)
            m_state->recDecode = rec::now() - decodeStart;
        const bool decodedOk = !img.isNull();
        if (!decodedOk
            && (m_failOnDecodeError
                || (m_cache && !m_previewKey.isEmpty()
                    && !m_cache->lookupPath(m_previewKey, CacheTier::Preview, false, m_reader).isEmpty()))) {
            // Leave the recognizable underlay visible instead of covering it
            // with a successful gray placeholder. A later asset_ready or Retry
            // recovers. That includes a thumb evicted right after arrival (#124)
            // and a corrupt viewer display image (#177).
            postToResponse(m_state, [](AsyncPhotoResponse *resp) {
                resp->fail(QStringLiteral("Could not decode image"));
            });
            return;
        }
        if (!decodedOk)
            img = makePlaceholder(m_state->requestedSize, m_isVideo);

        if (m_state->cancelled.loadAcquire() != 0)
            return;

        // Only cache genuinely decoded images — never poison RAM cache with placeholders.
        // The cached QImage shares its pixels with the delivered one (no copy). An image
        // bigger than half the budget would only push everything else out, so skip it.
        if (decodedOk && m_memMutex && m_memCache) {
            const qint64 bytes = img.sizeInBytes();
            QMutexLocker lock(m_memMutex);
            // The viewer closed while this was read: delivered to whoever still wants it, but
            // not kept, or tens of MB would stay behind the grid until the viewer next closes.
            const bool released = m_state->displayReleases && *m_state->displayReleases != m_state->displayReleasesAsked;
            if (!released && bytes > 0 && bytes <= m_memCache->maxCost() / 2)
                m_memCache->insert(m_memKey, new QImage(img), bytes);
        }

        postToResponse(m_state, [decoded = std::move(img), placeholder = !decodedOk](AsyncPhotoResponse *resp) mutable {
            resp->deliver(std::move(decoded), placeholder);
        });
    }

private:
    std::shared_ptr<ThumbImageProvider::ResponseState> m_state;
    QString m_path;
    QString m_memKey;
    QMutex *m_memMutex;
    QCache<QString, QImage> *m_memCache;
    bool m_isVideo = false;
    CacheManager *m_cache = nullptr;
    const CatalogDb *m_reader = nullptr;
    QString m_previewKey;
    bool m_failOnDecodeError = false; // arrived download or viewer display image: fail instead of gray placeholder
};

class RegionDecodeRunnable : public QRunnable {
public:
    // `fallback` runs on the pool thread, only when `path` fails to decode.
    RegionDecodeRunnable(std::shared_ptr<ThumbImageProvider::ResponseState> state,
                         QString path, std::function<QString()> fallback,
                         double nx, double ny, double nw, double nh, QSize out)
        : m_state(std::move(state)),
          m_path(std::move(path)),
          m_fallback(std::move(fallback)),
          m_nx(nx),
          m_ny(ny),
          m_nw(nw),
          m_nh(nh),
          m_out(out) {
        setAutoDelete(true);
    }

    static QImage decode(const QString &path, double nx, double ny, double nw, double nh,
                         const QSize &out, const std::function<bool()> &cancelled) {
        const QSize oriented = chitra::region::orientedSize(path);
        if (!oriented.isValid() || nw <= 0 || nh <= 0)
            return {};
        const int W = oriented.width();
        const int H = oriented.height();
        // The viewer snaps its rect to this file's pixel grid and places the result at
        // exactly that rect, so absorb the URL's decimal rounding instead of growing the
        // rect by a pixel; a grown rect is stretched into the smaller one and the detail
        // shifts against the base image when it appears.
        constexpr double kSlack = 1e-3;
        const int x = qBound(0, int(std::floor(nx * W + kSlack)), W - 1);
        const int y = qBound(0, int(std::floor(ny * H + kSlack)), H - 1);
        const int r = qBound(x + 1, int(std::ceil((nx + nw) * W - kSlack)), W);
        const int b = qBound(y + 1, int(std::ceil((ny + nh) * H - kSlack)), H);
        return chitra::region::decodeRegion(path, QRect(x, y, r - x, b - y), out, cancelled);
    }

    void run() override {
        auto cancelled = [state = m_state] { return state->cancelled.loadAcquire() != 0; };
        if (cancelled())
            return;
        const int64_t decodeStart = m_state->recAsked ? rec::now() : 0;
        QImage img = decode(m_path, m_nx, m_ny, m_nw, m_nh, m_out, cancelled);
        // A ProRAW or an over-cap original stays on the display derivative instead of
        // failing the detail and leaving only the upscaled fit image.
        if (img.isNull() && m_fallback && !cancelled()) {
            const QString fallback = m_fallback();
            if (!fallback.isEmpty() && fallback != m_path)
                img = decode(fallback, m_nx, m_ny, m_nw, m_nh, m_out, cancelled);
        }
        if (decodeStart)
            m_state->recDecode = rec::now() - decodeStart;
        if (cancelled())
            return;
        postToResponse(m_state, [decoded = std::move(img)](AsyncPhotoResponse *resp) mutable {
            if (decoded.isNull())
                resp->fail(QStringLiteral("Could not decode region"));
            else
                resp->deliver(std::move(decoded));
        });
    }

private:
    std::shared_ptr<ThumbImageProvider::ResponseState> m_state;
    QString m_path;
    std::function<QString()> m_fallback;
    double m_nx = 0;
    double m_ny = 0;
    double m_nw = 0;
    double m_nh = 0;
    QSize m_out;
};

// What an image id (the URL after "image://chitra/") names. The decoded-image caches
// key on all of it plus the size decoded, so a neighbour prefetched from its viewer URL
// is found by the viewer's own request.
struct ImageId {
    QString tierStr;
    QString key; // "<sourceId>|<assetId>"
    QString sourceId;
    QString assetId;
    QString queryPart;
};

ImageId parseImageId(const QString &id) {
    const int qpos = id.indexOf(QLatin1Char('?'));
    const QString cleanId = qpos >= 0 ? id.left(qpos) : id;
    ImageId out;
    out.queryPart = qpos >= 0 ? id.mid(qpos + 1) : QString();
    const int slash = cleanId.indexOf(QLatin1Char('/'));
    out.tierStr = slash > 0 ? cleanId.left(slash) : QStringLiteral("thumb");
    out.key = QUrl::fromPercentEncoding((slash > 0 ? cleanId.mid(slash + 1) : cleanId).toUtf8());
    const int sep = out.key.indexOf(QLatin1Char('|'));
    out.sourceId = sep > 0 ? out.key.left(sep) : QString();
    out.assetId = sep > 0 ? out.key.mid(sep + 1) : out.key;
    return out;
}

QSize targetSizeFor(CacheTier tier, const QSize &requestedSize) {
    return requestedSize.isValid() && !requestedSize.isEmpty()
        ? requestedSize
        : (tier == CacheTier::Thumb ? QSize(360, 360) : QSize(2560, 2560));
}

QString memKeyFor(const ImageId &id, const QSize &targetSize) {
    // One arg() call: a later one would read a percent-encoded revision (%2B) as a placeholder.
    return QStringLiteral("%1|%2|%3|%4x%5")
        .arg(id.tierStr, id.key, id.queryPart, QString::number(targetSize.width()),
             QString::number(targetSize.height()));
}

// The id Qt hands the provider for `url` (QQuickPixmap drops the scheme and host).
QString imageIdForUrl(const QString &url) {
    return QUrl(url).toString(QUrl::RemoveScheme | QUrl::RemoveAuthority).mid(1);
}

} // namespace

ThumbImageProvider::ThumbImageProvider(CatalogDb *db, CacheManager *cache,
                                       FetchCallback fetchCb, CancelCallback cancelCb)
    : m_db(db),
      m_cache(cache),
      m_fetchCb(std::move(fetchCb)),
      m_cancelCb(std::move(cancelCb)),
      m_memCache(kDefaultThumbBudgetBytes),
      m_displayCache(kDisplayBudgetBytes),
      m_thumbPaths(512),
      m_previewPaths(512) {
    m_pool.setMaxThreadCount(qBound(2, QThread::idealThreadCount() / 2, 6));
}

ThumbImageProvider::~ThumbImageProvider() {
    m_pool.clear();
    m_pool.waitForDone();
}

void ThumbImageProvider::setThumbnailBudget(qint64 bytes) {
    QMutexLocker lock(&m_memMutex);
    m_memCache.setMaxCost(qBound(kMinThumbBudgetBytes, bytes, kMaxThumbBudgetBytes));
}

qint64 ThumbImageProvider::thumbnailBudget() const {
    QMutexLocker lock(&m_memMutex);
    return m_memCache.maxCost();
}

int ThumbImageProvider::dropThumbnailsOfSize(int tilePixels) {
    // Cache keys end in the requested size (see memKey in requestImageResponse).
    const QString suffix = QStringLiteral("|%1x%1").arg(tilePixels);
    QMutexLocker lock(&m_memMutex);
    int dropped = 0;
    for (const QString &key : m_memCache.keys()) {
        if (key.endsWith(suffix))
            dropped += m_memCache.remove(key) ? 1 : 0;
    }
    return dropped;
}

void ThumbImageProvider::releaseDisplayCache() {
    {
        QMutexLocker lock(&m_memMutex);
        m_displayCache.clear();
        ++m_displayReleases;
    }
    region::releaseCaches();
}

void ThumbImageProvider::clearMemoryCache() {
    QMutexLocker lock(&m_memMutex);
    m_memCache.clear();
    m_displayCache.clear();
    m_thumbPaths.clear();
    m_previewPaths.clear();
    ++m_displayReleases;
}

qint64 ThumbImageProvider::memoryCacheBytes() const {
    QMutexLocker lock(&m_memMutex);
    return m_memCache.totalCost() + m_displayCache.totalCost();
}

qint64 ThumbImageProvider::thumbnailCacheBytes() const {
    QMutexLocker lock(&m_memMutex);
    return m_memCache.totalCost();
}

qint64 ThumbImageProvider::displayCacheBytes() const {
    QMutexLocker lock(&m_memMutex);
    return m_displayCache.totalCost();
}

const CatalogDb *ThumbImageProvider::reader() {
    std::call_once(m_readerOnce, [this] {
        if (!m_db)
            return;
        auto db = std::make_unique<CatalogDb>(m_db->dbPath());
        if (!db->openReadOnly())
            return;
        // Two indexed lookups per image: a small page cache serves them as well as SQLite's 2 MB.
        sqlite3_exec(db->handle(), "PRAGMA cache_size = -512;", nullptr, nullptr, nullptr);
        m_reader = std::move(db);
    });
    return m_reader ? m_reader.get() : m_db;
}

QString ThumbImageProvider::resolveDiskPath(const LightAsset &asset, CacheTier tier) {
    if (!m_cache)
        return {};

    for (const QString &key : CacheManager::lookupKeys(asset, tier)) {
        if (const QString p = m_cache->lookupPath(key, tier, true, reader()); !p.isEmpty())
            return p;
    }
    if (tier == CacheTier::Display && !asset.isVideo() && !asset.isEdited()) // the original has no edits
        return resolveDiskPath(asset, CacheTier::Original);
    return {};
}

void ThumbImageProvider::prefetchDisplay(const QString &currentUrl,
                                         const QVector<DisplayPrefetch> &neighbours) {
    QMutexLocker lock(&m_prefetchMutex);
    ++m_prefetchGen; // a read under way for the old pair keeps nothing
    m_prefetchCurrent = currentUrl.isEmpty() ? QString() : imageIdForUrl(currentUrl);
    m_prefetchPair = neighbours;
    m_prefetchNext = 0;
    startPrefetchLocked();
}

bool ThumbImageProvider::wantsReadAhead(const QString &sourceId, const QString &assetId) {
    QMutexLocker lock(&m_prefetchMutex);
    return std::any_of(m_prefetchPair.cbegin(), m_prefetchPair.cend(), [&](const DisplayPrefetch &n) {
        return n.asset.sourceId == sourceId && n.asset.assetId == assetId;
    });
}

bool ThumbImageProvider::readAheadPending() {
    QMutexLocker lock(&m_prefetchMutex);
    return m_prefetchRunning || m_prefetchNext < m_prefetchPair.size();
}

void ThumbImageProvider::startPrefetchLocked() {
    if (m_prefetchRunning || m_prefetchNext >= m_prefetchPair.size())
        return;
    m_prefetchRunning = true;
    // Behind every other image, and one at a time: the pool has two or more threads, so
    // the photo the user steps to next always finds one. Each neighbour is its own task,
    // so a request queued meanwhile goes before the second.
    m_pool.start([this] { runPrefetch(); }, -1);
}

void ThumbImageProvider::runPrefetch() {
    DisplayPrefetch item;
    QSize requested;
    quint64 gen = 0;
    {
        QMutexLocker lock(&m_prefetchMutex);
        if (m_prefetchNext >= m_prefetchPair.size()) {
            m_prefetchRunning = false;
            return;
        }
        item = m_prefetchPair.at(m_prefetchNext++);
        requested = m_viewerRequestSize;
        gen = m_prefetchGen;
    }
    readAhead(item, requested, gen);
    QMutexLocker lock(&m_prefetchMutex);
    m_prefetchRunning = false;
    startPrefetchLocked();
}

// Bytes to keep beside the neighbour cached as `memKey`: the photo on screen and, for
// the neighbour behind, the one ahead (the way the user is stepping wins), if in the viewer
// cache, each marked recently used so an insert evicts older photos first. A photo on
// screen still loading is counted as the biggest the cache takes. Called with
// m_prefetchMutex and m_memMutex held.
qint64 ThumbImageProvider::keptBesidePrefetchLocked(const QString &memKey, const QSize &target) {
    const QImage *current = m_displayCache.object(memKeyFor(parseImageId(m_prefetchCurrent), target));
    qint64 kept = current ? current->sizeInBytes() : m_displayCache.maxCost() / 2;
    for (const DisplayPrefetch &n : std::as_const(m_prefetchPair)) {
        const QString key = memKeyFor(parseImageId(imageIdForUrl(n.url)), target);
        if (key == memKey)
            break;
        if (const QImage *img = m_displayCache.object(key))
            kept += img->sizeInBytes();
    }
    return kept;
}

void ThumbImageProvider::readAhead(const DisplayPrefetch &item, const QSize &requested, quint64 gen) {
    // Without the viewer's size the key would never match its request.
    if (!requested.isValid() || requested.isEmpty())
        return;
    const QSize target = targetSizeFor(CacheTier::Display, requested);
    const QString memKey = memKeyFor(parseImageId(imageIdForUrl(item.url)), target);
    {
        QMutexLocker lock(&m_memMutex);
        if (m_displayCache.object(memKey)) // already there; now recently used
            return;
    }
    const LightAsset &asset = item.asset;
    const bool upload = asset.sourceId == QLatin1String("upload");
    // Marks the file used in the disk cache's LRU, as showing it would: a step onto it
    // finds it in memory and never looks. One SQL statement resolves both checksum-keyed and
    // composite-keyed Display (for edited and unedited photos alike) plus unedited Original.
    QString path;
    if (upload) {
        path = m_db ? reader()->uploadPath(asset.assetId) : QString();
    } else if (m_cache) {
        const CacheManager::ViewerPaths paths = m_cache->lookupViewerPaths(asset.sourceId, asset.assetId, reader());
        if (!paths.displayPath.isEmpty()) {
            path = paths.displayPath;
            m_cache->noteUse(path, paths.displayKey, CacheTier::Display);
        } else if (!asset.isVideo() && !paths.originalPath.isEmpty()) {
            path = paths.originalPath;
            m_cache->noteUse(path, paths.originalKey, CacheTier::Original);
        }
    }
    if (path.isEmpty() || !QFileInfo::exists(path)) {
        // Downloaded behind everything the user waits for, and never cancelled: a step
        // onto it later decodes it from disk. Not once the viewer has moved on.
        QMutexLocker lock(&m_prefetchMutex);
        if (!upload && m_fetchCb && gen == m_prefetchGen)
            m_fetchCb(asset.sourceId, asset.assetId, CacheTier::Display, false);
        return;
    }
    const auto fits = [&](qint64 bytes) {
        return bytes > 0 && bytes <= m_displayCache.maxCost() / 2
            && keptBesidePrefetchLocked(memKey, target) + bytes <= m_displayCache.maxCost();
    };
    {
        // Not worth decoding what couldn't be kept.
        const qint64 estimate = CacheManager::decodedBytes(path, target);
        QMutexLocker lock(&m_prefetchMutex);
        QMutexLocker memLock(&m_memMutex);
        if (gen != m_prefetchGen || !fits(estimate))
            return;
    }
    QImage img = CacheManager::decodeImage(path, target);
    if (img.isNull())
        return;
    QMutexLocker lock(&m_prefetchMutex);
    if (gen != m_prefetchGen || m_viewerRequestSize != requested)
        return; // the viewer moved on, or was resized
    QMutexLocker memLock(&m_memMutex);
    const qint64 cost = img.sizeInBytes();
    if (fits(cost))
        m_displayCache.insert(memKey, new QImage(std::move(img)), cost);
}

QQuickImageResponse *ThumbImageProvider::requestImageResponse(const QString &id, const QSize &requestedSize) {
    const ImageId parsed = parseImageId(id);
    const QString &tierStr = parsed.tierStr;
    const QString &key = parsed.key;
    const QString &sourceId = parsed.sourceId;
    const QString &assetId = parsed.assetId;

    if (tierStr == QLatin1String("region"))
        return requestRegion(key, sourceId, assetId, parsed.queryPart, requestedSize);

    const CacheTier tier = tierStr == QLatin1String("preview") ? CacheTier::Preview
        : tierStr == QLatin1String("display") ? CacheTier::Display : CacheTier::Thumb;
    QSize effectiveRequested = requestedSize;
    if ((!effectiveRequested.isValid() || effectiveRequested.isEmpty()) && !parsed.queryPart.isEmpty()) {
        const int px = QUrlQuery(parsed.queryPart).queryItemValue(QStringLiteral("px")).toInt();
        if (px > 0)
            effectiveRequested = QSize(px, px);
    }
    const QSize targetSize = targetSizeFor(tier, effectiveRequested);
    if (tier == CacheTier::Display) {
        QMutexLocker lock(&m_prefetchMutex);
        m_viewerRequestSize = requestedSize;
    }

    auto state = std::make_shared<ResponseState>();
    state->requestedSize = targetSize;
    if (rec::on())
        state->recAsked = rec::now();

    auto *response = new AsyncPhotoResponse(sourceId, assetId, tier, state, m_cancelCb);

    const QString memKey = memKeyFor(parsed, targetSize);

    QCache<QString, QImage> *memCache = tier == CacheTier::Display ? &m_displayCache : &m_memCache;
    {
        QMutexLocker lock(&m_memMutex);
        if (tier == CacheTier::Display) {
            state->displayReleases = &m_displayReleases;
            state->displayReleasesAsked = m_displayReleases;
        }
        if (const QImage *hit = memCache->object(memKey)) {
            QImage copy = *hit;
            state->recFrom = rec::ImageFrom::Memory;
            postToResponse(state, [img = std::move(copy)](AsyncPhotoResponse *resp) mutable {
                resp->deliver(std::move(img));
            });
            return response;
        }
    }

    // A tile's URL carries the thumbnail's checksum, which is its cache key: one that is on disk
    // needs nothing else from the catalog.
    if (tier == CacheTier::Thumb && m_cache) {
        const QString checksum = QUrlQuery(parsed.queryPart).queryItemValue(QStringLiteral("r"), QUrl::FullyDecoded);
        if (checksum.size() > 1) { // "0": it has none
            QString path;
            {
                QMutexLocker lock(&m_memMutex);
                if (const QString *cached = m_thumbPaths.object(checksum))
                    path = *cached;
            }
            if (!path.isEmpty() && !QFileInfo::exists(path)) {
                QMutexLocker lock(&m_memMutex);
                m_thumbPaths.remove(checksum);
                path.clear();
            }
            if (path.isEmpty()) {
                path = m_cache->lookupPath(checksum, CacheTier::Thumb, false, reader());
                if (!path.isEmpty()) {
                    QMutexLocker lock(&m_memMutex);
                    m_thumbPaths.insert(checksum, new QString(path), 1);
                }
            }
            if (!path.isEmpty()) {
                m_pool.start(new DecodeRunnable(state, path, memKey, &m_memMutex, memCache, false, m_cache, reader(), checksum),
                             decodePriority(CacheTier::Thumb));
                return response;
            }
        }
    }

    if (tier == CacheTier::Preview) {
        QString path;
        QString previewKey;
        const QString checksum = m_cache ? extractPreviewChecksum(parsed.queryPart) : QString();
        if (!checksum.isEmpty()) {
            // CacheManager::lookupKeys() uses thumbChecksum exclusively for Preview when present,
            // so a checksum from the URL avoids reading the full asset row from SQLite.
            previewKey = checksum;
            {
                QMutexLocker lock(&m_memMutex);
                if (const QString *cached = m_previewPaths.object(checksum))
                    path = *cached;
            }
            if (!path.isEmpty() && !QFileInfo::exists(path)) {
                QMutexLocker lock(&m_memMutex);
                m_previewPaths.remove(checksum);
                path.clear();
            }
            if (path.isEmpty()) {
                path = m_cache->lookupPath(checksum, CacheTier::Preview, false, reader());
                if (!path.isEmpty()) {
                    QMutexLocker lock(&m_memMutex);
                    m_previewPaths.insert(checksum, new QString(path), 1);
                }
            }
        } else {
            const auto assetOpt = m_db ? reader()->getAsset(sourceId, assetId) : std::nullopt;
            if (assetOpt) {
                path = resolveDiskPath(*assetOpt, tier);
                previewKey = CacheManager::lookupKeys(*assetOpt, CacheTier::Preview).constFirst();
            }
        }
        // This local-only layer has no remote waiter. A missing/corrupt preview
        // is a transparent 1px sentinel, never a gray successful photo or error
        // warning. QML uses its implicit dimensions to keep the existing cue.
        // Run above cached full thumbnails (0) and below viewer display (2) so
        // fast 160px previews are not stalled behind heavier thumbnail batches.
        m_pool.start([this, state, path, memKey, previewKey] {
            if (state->cancelled.loadAcquire())
                return;
            const int64_t decodeStart = state->recAsked ? rec::now() : 0;
            QImage pixels = path.isEmpty() ? QImage() : CacheManager::decodeImage(path, state->requestedSize);
            if (decodeStart)
                state->recDecode = rec::now() - decodeStart;
            // A preview on disk that doesn't decode is a failure; one not made yet isn't, and
            // isn't an image load either: the recording leaves it out.
            const bool broken = !path.isEmpty() && pixels.isNull();
            if (path.isEmpty())
                state->recAsked = 0; // read where the response delivers, after this post
            if (pixels.isNull()) {
                if (!previewKey.isEmpty()) {
                    QMutexLocker lock(&m_memMutex);
                    m_previewPaths.remove(previewKey);
                }
                // A stale row must not exclude this photo from later preparation.
                // Only invalidate metadata here; never remove another worker's file.
                if (m_db && !previewKey.isEmpty()) {
                    const QString rel = reader()->lookupCacheRelPath(previewKey, CacheTier::Preview);
                    if (!rel.isEmpty()) {
                        // A busy sidecar writer must not hold the shared reader's
                        // mutex while invalidation waits for the WAL write lock.
                        CatalogDb writer(m_db->dbPath());
                        if (writer.openExisting())
                            writer.removeCacheEntry(previewKey, CacheTier::Preview, rel);
                    }
                }
                pixels = QImage(1, 1, QImage::Format_ARGB32_Premultiplied);
                pixels.fill(Qt::transparent);
            } else if (!state->cancelled.loadAcquire()) {
                QMutexLocker lock(&m_memMutex);
                const int cost = qMin<qint64>(pixels.sizeInBytes(), INT_MAX);
                m_memCache.insert(memKey, new QImage(pixels), cost);
            }
            postToResponse(state, [pixels = std::move(pixels), broken](AsyncPhotoResponse *resp) mutable {
                resp->deliver(std::move(pixels), broken);
            });
        }, decodePriority(CacheTier::Preview));
        return response;
    }

    const auto assetOpt = m_db ? reader()->getAsset(sourceId, assetId) : std::nullopt;
    // A viewer or slideshow image is the photo or nothing: a stand-in would pass for a photo
    // (the viewer then keeps its thumbnail, a slideshow skips it). Tiles get the placeholder.
    const bool photoOrNothing = tier == CacheTier::Display;
    if (!assetOpt) {
        postToResponse(state, [size = state->requestedSize, photoOrNothing](AsyncPhotoResponse *resp) {
            if (photoOrNothing)
                resp->fail(QStringLiteral("No such photo"));
            else
                resp->deliver(makePlaceholder(size, false), true);
        });
        return response;
    }

    const LightAsset asset = *assetOpt;

    // A file waiting to upload is drawn from the file itself: nothing to fetch, nothing cached
    // on disk. A video, or a file that can't be read, shows the usual placeholder.
    if (asset.sourceId == QLatin1String("upload")) {
        const QString path = asset.isVideo() ? QString() : reader()->uploadPath(asset.assetId);
        if (path.isEmpty()) {
            postToResponse(state, [size = state->requestedSize, video = asset.isVideo(), photoOrNothing](AsyncPhotoResponse *resp) {
                if (photoOrNothing)
                    resp->fail(QStringLiteral("No still to show"));
                else
                    resp->deliver(makePlaceholder(size, video), !video); // a video has no still: expected
            });
        } else {
            m_pool.start(new DecodeRunnable(state, path, memKey, &m_memMutex, memCache, false, nullptr, nullptr, QString(),
                                            photoOrNothing),
                         decodePriority(tier));
        }
        return response;
    }

    const QString diskPath = resolveDiskPath(asset, tier);

    if (!diskPath.isEmpty() && QFileInfo::exists(diskPath)) {
        m_pool.start(
            new DecodeRunnable(state, diskPath, memKey, &m_memMutex, memCache,
                               asset.isVideo(), tier == CacheTier::Thumb ? m_cache : nullptr, reader(),
                               tier == CacheTier::Thumb ? (asset.thumbChecksum.isEmpty() ? asset.compositeKey() : asset.thumbChecksum)
                                                        : QString(),
                               tier == CacheTier::Display),
            tier == CacheTier::Display ? 2 : 0);
        return response;
    }

    // Remote iCloud asset not yet cached on disk: register waiter and request download.
    // Keep Thumb requests at normal priority (highPriority = false) so offscreen cacheBuffer tiles
    // never starve strictly-visible viewport tiles promoted by Backend::prioritizeViewport().
    state->recFrom = rec::ImageFrom::Download;
    state->remoteWaiter.storeRelease(1);
    const QString waitKey = cacheTierName(tier) + QLatin1Char('|') + key;
    {
        QMutexLocker lock(&m_waitMutex);
        WaiterEntry entry;
        entry.state = state;
        entry.sourceId = sourceId;
        entry.assetId = assetId;
        entry.memKey = memKey;
        entry.tier = tier;
        entry.isVideo = asset.isVideo();
        m_waiters.insert(waitKey, std::move(entry));
    }

    if (m_fetchCb)
        m_fetchCb(sourceId, assetId, tier, tier == CacheTier::Display);

    return response;
}

bool ThumbImageProvider::onAssetReady(const QString &sourceId, const QString &assetId,
                                      CacheTier tier, const QString &localPath) {
    const QString key = sourceId + QLatin1Char('|') + assetId;
    const QString waitKey = cacheTierName(tier) + QLatin1Char('|') + key;

    QList<WaiterEntry> waiting;
    {
        QMutexLocker lock(&m_waitMutex);
        waiting = m_waiters.values(waitKey);
        m_waiters.remove(waitKey);
    }

    bool served = false;
    for (const WaiterEntry &entry : waiting) {
        if (!entry.state || entry.state->cancelled.loadAcquire() != 0)
            continue;
        {
            QMutexLocker lock(&entry.state->responseLock);
            if (!entry.state->response)
                continue;
        }
        served = true;
        if (entry.region) {
            // Region waiters only ever wait for the display tier, so there is no fallback.
            m_pool.start(new RegionDecodeRunnable(entry.state, localPath, {}, entry.regionX,
                                                  entry.regionY, entry.regionW, entry.regionH, entry.regionOut),
                         2);
        } else {
            m_pool.start(
                new DecodeRunnable(entry.state, localPath, entry.memKey, &m_memMutex,
                                   tier == CacheTier::Display ? &m_displayCache : &m_memCache, entry.isVideo,
                                   nullptr, nullptr, QString(),
                                   tier == CacheTier::Thumb || tier == CacheTier::Display),
                tier == CacheTier::Display ? 2 : 1);
        }
    }
    return served;
}

QQuickImageResponse *ThumbImageProvider::requestRegion(const QString &key, const QString &sourceId,
                                                       const QString &assetId, const QString &query,
                                                       const QSize &requestedSize) {
    QUrlQuery q(query);
    const bool askedOriginal = q.queryItemValue(QStringLiteral("s")) == QLatin1String("original");
    double x = qBound(0.0, q.queryItemValue(QStringLiteral("x")).toDouble(), 1.0);
    double y = qBound(0.0, q.queryItemValue(QStringLiteral("y")).toDouble(), 1.0);
    double w = q.queryItemValue(QStringLiteral("w")).toDouble();
    double h = q.queryItemValue(QStringLiteral("h")).toDouble();
    if (x + w > 1.0)
        w = 1.0 - x;
    if (y + h > 1.0)
        h = 1.0 - y;

    auto state = std::make_shared<ResponseState>();
    state->requestedSize = requestedSize;
    state->recRegion = true;
    if (rec::on())
        state->recAsked = rec::now();
    // An empty cancel callback: dropping a region must not cancel the original download
    // the base image, or the next region, is still waiting on.
    auto *response = new AsyncPhotoResponse(sourceId, assetId, CacheTier::Display, state, {});

    const auto failNow = [response, state](const QString &reason) {
        postToResponse(state, [reason](AsyncPhotoResponse *resp) { resp->fail(reason); });
        return response;
    };
    if (w <= 1e-6 || h <= 1e-6)
        return failNow(QStringLiteral("Empty region"));

    const auto assetOpt = m_db ? reader()->getAsset(sourceId, assetId) : std::nullopt;
    if (!assetOpt || assetOpt->isVideo())
        return failNow(QStringLiteral("No still image"));
    const LightAsset asset = *assetOpt;

    const auto lookup = [this](const QString &cacheKey, CacheTier tier) {
        return (m_cache && !cacheKey.isEmpty()) ? m_cache->lookupPath(cacheKey, tier, false, reader()) : QString();
    };
    const auto displayPath = [&]() {
        const QString primary = !asset.editedChecksum.isEmpty() ? asset.editedChecksum : asset.compositeKey();
        if (QString p = lookup(primary, CacheTier::Display); !p.isEmpty())
            return p;
        if (primary != asset.compositeKey())
            return lookup(asset.compositeKey(), CacheTier::Display);
        return QString();
    };
    const auto originalPath = [&]() {
        if (asset.isEdited())
            return QString();
        if (QString p = lookup(asset.originalChecksum, CacheTier::Original); !p.isEmpty())
            return p;
        return lookup(asset.compositeKey(), CacheTier::Original);
    };

    // Edited photos stay on the edited derivative. An unedited original is used only when
    // the view asked for it and the file is already cached; otherwise the display image.
    // Downloading the original is Backend::requestViewerOriginal()'s job alone: it can
    // cancel it, while this response cannot (#10).
    const bool useOriginal = askedOriginal && !asset.isEdited();
    QString path = useOriginal ? originalPath() : QString();
    if (!path.isEmpty() && !QFileInfo::exists(path))
        path.clear();
    const bool onOriginal = !path.isEmpty();
    if (path.isEmpty())
        path = displayPath();
    if (path.isEmpty() && !asset.isEdited())
        path = originalPath();

    const QSize out = requestedSize.isValid() && !requestedSize.isEmpty()
        ? requestedSize
        : QSize(1920, 1920);
    if (!path.isEmpty() && QFileInfo::exists(path)) {
        std::function<QString()> fallback;
        if (onOriginal) {
            // Runs later on the pool thread: capture by value.
            fallback = [cache = m_cache, reader = reader(), asset]() -> QString {
                if (!cache)
                    return {};
                const QString primary = !asset.editedChecksum.isEmpty() ? asset.editedChecksum : asset.compositeKey();
                if (QString p = cache->lookupPath(primary, CacheTier::Display, false, reader); !p.isEmpty())
                    return p;
                return primary != asset.compositeKey()
                    ? cache->lookupPath(asset.compositeKey(), CacheTier::Display, false, reader)
                    : QString();
            };
        }
        m_pool.start(new RegionDecodeRunnable(state, path, std::move(fallback), x, y, w, h, out), 2);
        return response;
    }
    const CacheTier fetchTier = CacheTier::Display;

    state->recFrom = rec::ImageFrom::Download;
    state->remoteWaiter.storeRelease(1);
    const QString waitKey = cacheTierName(fetchTier) + QLatin1Char('|') + key;
    {
        QMutexLocker lock(&m_waitMutex);
        WaiterEntry entry;
        entry.state = state;
        entry.sourceId = sourceId;
        entry.assetId = assetId;
        entry.tier = fetchTier;
        entry.region = true;
        entry.regionX = x;
        entry.regionY = y;
        entry.regionW = w;
        entry.regionH = h;
        entry.regionOut = out;
        m_waiters.insert(waitKey, std::move(entry));
    }
    if (m_fetchCb)
        m_fetchCb(sourceId, assetId, fetchTier, true);
    return response;
}

void ThumbImageProvider::onAssetFailed(const QString &sourceId, const QString &assetId,
                                       CacheTier tier, const QString &reason) {
    const QString key = sourceId + QLatin1Char('|') + assetId;
    const QString waitKey = cacheTierName(tier) + QLatin1Char('|') + key;

    QList<WaiterEntry> waiting;
    {
        QMutexLocker lock(&m_waitMutex);
        waiting = m_waiters.values(waitKey);
        m_waiters.remove(waitKey);
    }

    const QString errMsg = reason.isEmpty() ? QStringLiteral("Asset download failed") : reason;
    for (const WaiterEntry &entry : waiting) {
        if (!entry.state || entry.state->cancelled.loadAcquire() != 0)
            continue;
        postToResponse(entry.state, [errMsg](AsyncPhotoResponse *resp) { resp->fail(errMsg); });
    }
}

bool ThumbImageProvider::hasLiveWaiter(const QString &sourceId, const QString &assetId, CacheTier tier) const {
    const QString waitKey = cacheTierName(tier) + QLatin1Char('|') + sourceId + QLatin1Char('|') + assetId;
    QMutexLocker lock(&m_waitMutex);
    for (auto it = m_waiters.constFind(waitKey); it != m_waiters.cend() && it.key() == waitKey; ++it) {
        const auto &state = it.value().state;
        if (!state || state->cancelled.loadAcquire() != 0)
            continue;
        // A response Qt deleted without cancelling it waits for nothing either.
        QMutexLocker responseLock(&state->responseLock);
        if (state->response)
            return true;
    }
    return false;
}

QStringList ThumbImageProvider::failAllWaitersForSource(const QString &sourceId) {
    QList<WaiterEntry> toFail;
    {
        QMutexLocker lock(&m_waitMutex);
        for (auto it = m_waiters.begin(); it != m_waiters.end();) {
            if (it.value().sourceId == sourceId) {
                toFail.push_back(it.value());
                it = m_waiters.erase(it);
            } else {
                ++it;
            }
        }
    }

    QStringList failedDisplayKeys;
    const QString errMsg = QStringLiteral("Source disconnected");
    for (const WaiterEntry &entry : toFail) {
        if (!entry.state || entry.state->cancelled.loadAcquire() != 0)
            continue;
        if (entry.tier == CacheTier::Display && !entry.region)
            failedDisplayKeys.push_back(entry.sourceId + QLatin1Char('|') + entry.assetId);
        postToResponse(entry.state, [errMsg](AsyncPhotoResponse *resp) { resp->fail(errMsg); });
    }
    return failedDisplayKeys;
}

QStringList ThumbImageProvider::failWaitersForSourceTier(const QString &sourceId, CacheTier tier,
                                                         const QString &reason) {
    QList<WaiterEntry> toFail;
    {
        QMutexLocker lock(&m_waitMutex);
        for (auto it = m_waiters.begin(); it != m_waiters.end();) {
            if (it.value().sourceId == sourceId && it.value().tier == tier) {
                toFail.push_back(it.value());
                it = m_waiters.erase(it);
            } else {
                ++it;
            }
        }
    }

    QStringList failedKeys;
    const QString errMsg = reason.isEmpty() ? QStringLiteral("Asset download failed") : reason;
    for (const WaiterEntry &entry : toFail) {
        if (!entry.state || entry.state->cancelled.loadAcquire() != 0)
            continue;
        if (!entry.region)
            failedKeys.push_back(entry.sourceId + QLatin1Char('|') + entry.assetId);
        postToResponse(entry.state, [errMsg](AsyncPhotoResponse *resp) { resp->fail(errMsg); });
    }
    return failedKeys;
}

} // namespace chitra

#include "thumbimageprovider.moc"
