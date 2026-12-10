#include "thumbimageprovider.h"

#include <QAtomicInt>
#include <QBuffer>
#include <QFileInfo>

#include <cmath>
#include <QMetaObject>
#include <QPainter>
#include <QPointer>
#include <QRunnable>
#include <QThread>
#include <QUrl>
#include <QUrlQuery>

#include "cachemanager.h"
#include "catalogdb.h"
#include "regiondecoder.h"

#include <functional>

namespace chitra {

// Shared thread-safe cancel & metadata state so pool threads never dereference QQuickImageResponse.
struct ThumbImageProvider::ResponseState {
    QAtomicInt cancelled{0};
    QAtomicInt remoteWaiter{0};
    QSize requestedSize;
};

namespace {

constexpr int kLocalThumbMaxDim = 480;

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
          m_cancelCb(std::move(cancelCb)) {}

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

    void deliver(QImage img) {
        if (m_state->cancelled.loadAcquire() != 0)
            return;
        m_errorString.clear();
        m_image = std::move(img);
        emit finished();
    }

    void fail(const QString &reason) {
        if (m_state->cancelled.loadAcquire() != 0)
            return;
        m_image = QImage();
        m_errorString = reason.isEmpty() ? QStringLiteral("Asset load failed") : reason;
        emit finished();
    }

private:
    QString m_sourceId;
    QString m_assetId;
    CacheTier m_tier;
    std::shared_ptr<ThumbImageProvider::ResponseState> m_state;
    ThumbImageProvider::CancelCallback m_cancelCb;
    QImage m_image;
    QString m_errorString;
};

class DecodeRunnable : public QRunnable {
public:
    DecodeRunnable(QPointer<AsyncPhotoResponse> response,
                   std::shared_ptr<ThumbImageProvider::ResponseState> state,
                   QString path,
                   QString memKey,
                   QMutex *memMutex,
                   QCache<QString, QImage> *memCache,
                   bool isVideo,
                   CacheManager *cache = nullptr,
                   QString saveThumbKey = QString())
        : m_response(response),
          m_state(std::move(state)),
          m_path(std::move(path)),
          m_memKey(std::move(memKey)),
          m_memMutex(memMutex),
          m_memCache(memCache),
          m_isVideo(isVideo),
          m_cache(cache),
          m_saveThumbKey(std::move(saveThumbKey)) {
        setAutoDelete(true);
    }

    void run() override {
        if (m_state->cancelled.loadAcquire() != 0)
            return;

        QImage img = CacheManager::decodeImage(m_path, m_state->requestedSize);
        const bool decodedOk = !img.isNull();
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
            if (bytes > 0 && bytes <= m_memCache->maxCost() / 2)
                m_memCache->insert(m_memKey, new QImage(img), bytes);
        }

        // Shallow copy (implicitly shared) so we can deliver immediately to QML and
        // persist the scaled Tier 1 JPEG thumbnail right here without double-decoding.
        QImage thumbSource;
        const bool shouldPersistThumb = decodedOk && m_cache && !m_saveThumbKey.isEmpty();
        if (shouldPersistThumb)
            thumbSource = img;

        auto state = m_state;
        QMetaObject::invokeMethod(
            m_response.data(),
            [resp = m_response, state = std::move(state), decoded = std::move(img)]() mutable {
                if (resp && state->cancelled.loadAcquire() == 0)
                    resp->deliver(std::move(decoded));
            },
            Qt::QueuedConnection);

        if (shouldPersistThumb && m_state->cancelled.loadAcquire() == 0
            && m_cache->lookupPath(m_saveThumbKey, CacheTier::Thumb, false).isEmpty()) {
            if (thumbSource.width() > kLocalThumbMaxDim || thumbSource.height() > kLocalThumbMaxDim) {
                thumbSource = thumbSource.scaled(
                    kLocalThumbMaxDim, kLocalThumbMaxDim, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            }
            QByteArray jpegBytes;
            QBuffer buffer(&jpegBytes);
            if (buffer.open(QIODevice::WriteOnly) && thumbSource.save(&buffer, "JPEG", 84))
                m_cache->storeBytes(m_saveThumbKey, CacheTier::Thumb, QStringLiteral("jpg"), jpegBytes);
        }
    }

private:
    QPointer<AsyncPhotoResponse> m_response;
    std::shared_ptr<ThumbImageProvider::ResponseState> m_state;
    QString m_path;
    QString m_memKey;
    QMutex *m_memMutex;
    QCache<QString, QImage> *m_memCache;
    bool m_isVideo = false;
    CacheManager *m_cache = nullptr;
    QString m_saveThumbKey;
};

class RegionDecodeRunnable : public QRunnable {
public:
    // `fallback` runs on the pool thread, only when `path` fails to decode.
    RegionDecodeRunnable(QPointer<AsyncPhotoResponse> response,
                         std::shared_ptr<ThumbImageProvider::ResponseState> state,
                         QString path, std::function<QString()> fallback,
                         double nx, double ny, double nw, double nh, QSize out)
        : m_response(response),
          m_state(std::move(state)),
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
        const int x = qBound(0, int(std::floor(nx * W)), W - 1);
        const int y = qBound(0, int(std::floor(ny * H)), H - 1);
        const int r = qBound(x + 1, int(std::ceil((nx + nw) * W)), W);
        const int b = qBound(y + 1, int(std::ceil((ny + nh) * H)), H);
        return chitra::region::decodeRegion(path, QRect(x, y, r - x, b - y), out, cancelled);
    }

    void run() override {
        auto cancelled = [state = m_state] { return state->cancelled.loadAcquire() != 0; };
        if (cancelled())
            return;
        QImage img = decode(m_path, m_nx, m_ny, m_nw, m_nh, m_out, cancelled);
        // A ProRAW or an over-cap original stays on the display derivative instead of
        // failing the detail and leaving only the upscaled fit image.
        if (img.isNull() && m_fallback && !cancelled()) {
            const QString fallback = m_fallback();
            if (!fallback.isEmpty() && fallback != m_path)
                img = decode(fallback, m_nx, m_ny, m_nw, m_nh, m_out, cancelled);
        }
        if (cancelled())
            return;
        QMetaObject::invokeMethod(
            m_response.data(),
            [resp = m_response, state = m_state, decoded = std::move(img)]() mutable {
                if (!resp || state->cancelled.loadAcquire() != 0)
                    return;
                if (decoded.isNull())
                    resp->fail(QStringLiteral("Could not decode region"));
                else
                    resp->deliver(std::move(decoded));
            },
            Qt::QueuedConnection);
    }

private:
    QPointer<AsyncPhotoResponse> m_response;
    std::shared_ptr<ThumbImageProvider::ResponseState> m_state;
    QString m_path;
    std::function<QString()> m_fallback;
    double m_nx = 0;
    double m_ny = 0;
    double m_nw = 0;
    double m_nh = 0;
    QSize m_out;
};

} // namespace

ThumbImageProvider::ThumbImageProvider(CatalogDb *db, CacheManager *cache,
                                       FetchCallback fetchCb, CancelCallback cancelCb)
    : m_db(db),
      m_cache(cache),
      m_fetchCb(std::move(fetchCb)),
      m_cancelCb(std::move(cancelCb)),
      m_memCache(kDefaultThumbBudgetBytes),
      m_displayCache(kDisplayBudgetBytes) {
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

void ThumbImageProvider::clearThumbnailCache() {
    QMutexLocker lock(&m_memMutex);
    m_memCache.clear();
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
    }
    region::releaseCaches();
}

void ThumbImageProvider::clearMemoryCache() {
    QMutexLocker lock(&m_memMutex);
    m_memCache.clear();
    m_displayCache.clear();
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

QString ThumbImageProvider::resolveDiskPath(const LightAsset &asset, CacheTier tier) const {
    if (!m_cache)
        return {};

    if (asset.isLocal()) {
        if (asset.isVideo())
            return {};
        if (tier == CacheTier::Thumb) {
            const QString thumbKey = asset.thumbChecksum.isEmpty() ? asset.compositeKey() : asset.thumbChecksum;
            if (const QString p = m_cache->lookupPath(thumbKey, CacheTier::Thumb, false); !p.isEmpty())
                return p;
            return asset.localPath;
        }
        return asset.localPath;
    }

    const QString primaryKey = (tier == CacheTier::Thumb && !asset.thumbChecksum.isEmpty())
        ? asset.thumbChecksum
        : (tier == CacheTier::Display && !asset.editedChecksum.isEmpty())
            ? asset.editedChecksum
            : asset.compositeKey();

    if (const QString p = m_cache->lookupPath(primaryKey, tier, tier != CacheTier::Thumb); !p.isEmpty())
        return p;
    if (primaryKey != asset.compositeKey()) {
        if (const QString p = m_cache->lookupPath(asset.compositeKey(), tier, tier != CacheTier::Thumb); !p.isEmpty())
            return p;
    }
    if (tier == CacheTier::Display && !asset.isVideo()) {
        if (!asset.originalChecksum.isEmpty()) {
            if (const QString orig = m_cache->lookupPath(asset.originalChecksum, CacheTier::Original, true); !orig.isEmpty())
                return orig;
        }
        if (const QString orig = m_cache->lookupPath(asset.compositeKey(), CacheTier::Original, true); !orig.isEmpty())
            return orig;
    }
    return {};
}

QQuickImageResponse *ThumbImageProvider::requestImageResponse(const QString &id, const QSize &requestedSize) {
    const int qpos = id.indexOf(QLatin1Char('?'));
    const QString cleanId = qpos >= 0 ? id.left(qpos) : id;
    const QString queryPart = qpos >= 0 ? id.mid(qpos + 1) : QString();

    const int slash = cleanId.indexOf(QLatin1Char('/'));
    const QString tierStr = slash > 0 ? cleanId.left(slash) : QStringLiteral("thumb");
    const QString encodedKey = slash > 0 ? cleanId.mid(slash + 1) : cleanId;
    const QString key = QUrl::fromPercentEncoding(encodedKey.toUtf8());

    const int sep = key.indexOf(QLatin1Char('|'));
    const QString sourceId = sep > 0 ? key.left(sep) : QString();
    const QString assetId = sep > 0 ? key.mid(sep + 1) : key;

    if (tierStr == QLatin1String("region"))
        return requestRegion(key, sourceId, assetId, queryPart, requestedSize);

    const CacheTier tier = (tierStr == QLatin1String("display")) ? CacheTier::Display : CacheTier::Thumb;
    const QSize targetSize = requestedSize.isValid() && !requestedSize.isEmpty()
        ? requestedSize
        : (tier == CacheTier::Thumb ? QSize(360, 360) : QSize(2560, 2560));

    auto state = std::make_shared<ResponseState>();
    state->requestedSize = targetSize;

    auto *response = new AsyncPhotoResponse(sourceId, assetId, tier, state, m_cancelCb);

    const QString memKey = QStringLiteral("%1|%2|%3|%4x%5")
        .arg(tierStr, key, queryPart)
        .arg(targetSize.width())
        .arg(targetSize.height());

    QCache<QString, QImage> *memCache = tier == CacheTier::Display ? &m_displayCache : &m_memCache;
    {
        QMutexLocker lock(&m_memMutex);
        if (const QImage *hit = memCache->object(memKey)) {
            QImage copy = *hit;
            QMetaObject::invokeMethod(
                response,
                [resp = QPointer<AsyncPhotoResponse>(response), state, img = std::move(copy)]() mutable {
                    if (resp && state->cancelled.loadAcquire() == 0)
                        resp->deliver(std::move(img));
                },
                Qt::QueuedConnection);
            return response;
        }
    }

    const auto assetOpt = m_db ? m_db->getAsset(sourceId, assetId) : std::nullopt;
    if (!assetOpt) {
        QMetaObject::invokeMethod(
            response,
            [resp = QPointer<AsyncPhotoResponse>(response), state]() {
                if (resp && state->cancelled.loadAcquire() == 0)
                    resp->deliver(makePlaceholder(state->requestedSize, false));
            },
            Qt::QueuedConnection);
        return response;
    }

    const LightAsset asset = *assetOpt;

    // Short-circuit local videos on both Thumb and Display tiers to the play-triangle placeholder
    // instead of feeding .mov/.mp4 bytes to QImageReader.
    if (asset.isLocal() && asset.isVideo()) {
        QMetaObject::invokeMethod(
            response,
            [resp = QPointer<AsyncPhotoResponse>(response), state]() {
                if (resp && state->cancelled.loadAcquire() == 0)
                    resp->deliver(makePlaceholder(state->requestedSize, true));
            },
            Qt::QueuedConnection);
        return response;
    }

    const QString diskPath = resolveDiskPath(asset, tier);

    if (!diskPath.isEmpty() && QFileInfo::exists(diskPath)) {
        // For local uncached images, let DecodeRunnable decode localPath once and persist the
        // scaled JPEG thumbnail directly instead of triggering m_fetchCb concurrently.
        QString saveThumbKey;
        if (asset.isLocal() && tier == CacheTier::Thumb && diskPath == asset.localPath) {
            saveThumbKey = asset.thumbChecksum.isEmpty() ? asset.compositeKey() : asset.thumbChecksum;
        }

        m_pool.start(
            new DecodeRunnable(response, state, diskPath, memKey, &m_memMutex, memCache,
                               asset.isVideo(), saveThumbKey.isEmpty() ? nullptr : m_cache, saveThumbKey),
            tier == CacheTier::Display ? 2 : 0);
        return response;
    }

    // Remote iCloud asset not yet cached on disk: register waiter and request download.
    // Keep Thumb requests at normal priority (highPriority = false) so offscreen cacheBuffer tiles
    // never starve strictly-visible viewport tiles promoted by Backend::prioritizeViewport().
    state->remoteWaiter.storeRelease(1);
    const QString waitKey = cacheTierName(tier) + QLatin1Char('|') + key;
    {
        QMutexLocker lock(&m_waitMutex);
        WaiterEntry entry;
        entry.response = response;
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
        auto *resp = qobject_cast<AsyncPhotoResponse *>(entry.response.data());
        if (!resp)
            continue;
        served = true;
        if (entry.region) {
            // Region waiters only ever wait for the display tier, so there is no fallback.
            m_pool.start(new RegionDecodeRunnable(resp, entry.state, localPath, {}, entry.regionX,
                                                  entry.regionY, entry.regionW, entry.regionH, entry.regionOut),
                         2);
        } else {
            m_pool.start(
                new DecodeRunnable(resp, entry.state, localPath, entry.memKey, &m_memMutex,
                                   tier == CacheTier::Display ? &m_displayCache : &m_memCache, entry.isVideo),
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
    // An empty cancel callback: dropping a region must not cancel the original download
    // the base image, or the next region, is still waiting on.
    auto *response = new AsyncPhotoResponse(sourceId, assetId, CacheTier::Display, state, {});

    const auto failNow = [response, state](const QString &reason) {
        QMetaObject::invokeMethod(
            response,
            [resp = QPointer<AsyncPhotoResponse>(response), state, reason]() {
                if (resp && state->cancelled.loadAcquire() == 0)
                    resp->fail(reason);
            },
            Qt::QueuedConnection);
        return response;
    };
    if (w <= 1e-6 || h <= 1e-6)
        return failNow(QStringLiteral("Empty region"));

    const auto assetOpt = m_db ? m_db->getAsset(sourceId, assetId) : std::nullopt;
    if (!assetOpt || assetOpt->isVideo())
        return failNow(QStringLiteral("No still image"));
    const LightAsset asset = *assetOpt;

    const auto lookup = [this](const QString &cacheKey, CacheTier tier) {
        return (m_cache && !cacheKey.isEmpty()) ? m_cache->lookupPath(cacheKey, tier, false) : QString();
    };
    const auto displayPath = [&]() {
        if (asset.isLocal())
            return asset.localPath;
        const QString primary = !asset.editedChecksum.isEmpty() ? asset.editedChecksum : asset.compositeKey();
        if (QString p = lookup(primary, CacheTier::Display); !p.isEmpty())
            return p;
        if (primary != asset.compositeKey())
            return lookup(asset.compositeKey(), CacheTier::Display);
        return QString();
    };
    const auto originalPath = [&]() {
        if (asset.isLocal() || asset.isEdited())
            return QString();
        if (QString p = lookup(asset.originalChecksum, CacheTier::Original); !p.isEmpty())
            return p;
        return lookup(asset.compositeKey(), CacheTier::Original);
    };

    // Edited photos stay on the edited derivative. An unedited original is used only when
    // the view asked for it and the file is already cached; otherwise the display image.
    // Downloading the original is Backend::requestViewerOriginal()'s job alone: it can
    // cancel it, while this response cannot (#10).
    const bool useOriginal = askedOriginal && !asset.isEdited() && !asset.isLocal();
    QString path = useOriginal ? originalPath() : QString();
    if (!path.isEmpty() && !QFileInfo::exists(path))
        path.clear();
    const bool onOriginal = !path.isEmpty();
    if (path.isEmpty())
        path = displayPath();
    if (path.isEmpty() && !asset.isEdited())
        path = originalPath();
    if (path.isEmpty() && asset.isLocal())
        return failNow(QStringLiteral("Local file missing"));

    const QSize out = requestedSize.isValid() && !requestedSize.isEmpty()
        ? requestedSize
        : QSize(1920, 1920);
    if (!path.isEmpty() && QFileInfo::exists(path)) {
        std::function<QString()> fallback;
        if (onOriginal) {
            // Runs later on the pool thread: capture by value.
            fallback = [cache = m_cache, asset]() -> QString {
                if (!cache)
                    return {};
                const QString primary = !asset.editedChecksum.isEmpty() ? asset.editedChecksum : asset.compositeKey();
                if (QString p = cache->lookupPath(primary, CacheTier::Display, false); !p.isEmpty())
                    return p;
                return primary != asset.compositeKey()
                    ? cache->lookupPath(asset.compositeKey(), CacheTier::Display, false)
                    : QString();
            };
        }
        m_pool.start(new RegionDecodeRunnable(response, state, path, std::move(fallback), x, y, w, h, out), 2);
        return response;
    }
    const CacheTier fetchTier = CacheTier::Display;

    state->remoteWaiter.storeRelease(1);
    const QString waitKey = cacheTierName(fetchTier) + QLatin1Char('|') + key;
    {
        QMutexLocker lock(&m_waitMutex);
        WaiterEntry entry;
        entry.response = response;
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
        auto *resp = qobject_cast<AsyncPhotoResponse *>(entry.response.data());
        if (!resp)
            continue;
        QMetaObject::invokeMethod(
            resp,
            [ptr = QPointer<AsyncPhotoResponse>(resp), state = entry.state, errMsg]() {
                if (ptr && state->cancelled.loadAcquire() == 0)
                    ptr->fail(errMsg);
            },
            Qt::QueuedConnection);
    }
}

void ThumbImageProvider::failAllWaitersForSource(const QString &sourceId) {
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

    const QString errMsg = QStringLiteral("Source disconnected");
    for (const WaiterEntry &entry : toFail) {
        if (!entry.state || entry.state->cancelled.loadAcquire() != 0)
            continue;
        auto *resp = qobject_cast<AsyncPhotoResponse *>(entry.response.data());
        if (!resp)
            continue;
        QMetaObject::invokeMethod(
            resp,
            [ptr = QPointer<AsyncPhotoResponse>(resp), state = entry.state, errMsg]() {
                if (ptr && state->cancelled.loadAcquire() == 0)
                    ptr->fail(errMsg);
            },
            Qt::QueuedConnection);
    }
}

} // namespace chitra

#include "thumbimageprovider.moc"
