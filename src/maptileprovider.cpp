#include "maptileprovider.h"

#include "basemap.h"

#include <QMetaObject>
#include <QThread>

#include <algorithm>
#include <cmath>

namespace chitra {

namespace {

constexpr int kMinTileZoom = 0;
constexpr int kMaxTileZoom = 19;

QImage transparentTile() {
    QImage img(1, 1, QImage::Format_RGBA8888);
    img.fill(Qt::transparent);
    return img;
}

} // namespace

MapTileResponse::MapTileResponse(MapTileProvider *provider, QString key)
    : m_provider(provider), m_key(std::move(key)) {}

MapTileResponse::~MapTileResponse() {
    if (m_provider && !m_finished.load())
        m_provider->detachWaiter(m_key, this);
}

QQuickTextureFactory *MapTileResponse::textureFactory() const {
    if (m_image.isNull())
        return nullptr;
    return QQuickTextureFactory::textureFactoryForImage(m_image);
}

void MapTileResponse::cancel() {
    if (m_cancelled.exchange(true))
        return;
    if (m_provider)
        m_provider->detachWaiter(m_key, this);
    if (!m_finished.exchange(true))
        emit finished();
}

void MapTileResponse::finishWithImage(QImage image) {
    if (m_cancelled.load() || m_finished.exchange(true))
        return;
    m_image = std::move(image);
    emit finished();
}

void MapTileResponse::finishEmpty(const QString &error) {
    if (m_cancelled.load() || m_finished.exchange(true))
        return;
    m_error = error;
    m_image = transparentTile();
    emit finished();
}

MapTileProvider::MapTileProvider(const QString &basemapPath)
    : m_basemap(std::make_unique<Basemap>(basemapPath)),
      m_memCache(kDefaultMemCacheBytes) {
    m_renderPool.setMaxThreadCount(std::clamp(QThread::idealThreadCount() / 2, 2, 4));
}

MapTileProvider::~MapTileProvider() { stop(); }

void MapTileProvider::stop() {
    {
        QMutexLocker locker(&m_mutex); // a request under way starts its thread before this, or none
        m_stopping.store(true);
    }
    m_renderPool.waitForDone();
}

void MapTileProvider::setViewportPixels(int widthPx, int heightPx) {
    if (widthPx <= 0 || heightPx <= 0)
        return;
    const qint64 w = std::min(widthPx, 8192);
    const qint64 h = std::min(heightPx, 8192);
    // Budget for ~1.5 full physical viewports of decoded tiles (4 bytes/px); active viewport
    // textures are already resident in Qt's scene graph.
    const qint64 wanted = (w * h * 4LL * 3LL) / 2LL;
    const qint64 budget = std::clamp(wanted, kMinMemCacheBytes, kMaxMemCacheBytes);
    QMutexLocker locker(&m_mutex);
    if (m_memCacheBudget != budget) {
        m_memCacheBudget = budget;
        m_memCache.setMaxCost(int(budget));
    }
}

qint64 MapTileProvider::memCacheBudget() const {
    QMutexLocker locker(&m_mutex);
    return m_memCacheBudget;
}

void MapTileProvider::setViewFocus(int z, double centerX, double centerY, double halfWidth, double halfHeight) {
    QMutexLocker locker(&m_mutex);
    m_focusZ = z;
    m_focusX = centerX;
    m_focusY = centerY;
    m_focusHalfWidth = halfWidth;
    m_focusHalfHeight = halfHeight;
}

int MapTileProvider::renderPriority(int z, int x, int y) const {
    QMutexLocker locker(&m_mutex);
    return priorityLocked(z, x, y);
}

int MapTileProvider::priorityLocked(int z, int x, int y) const {
    if (z != m_focusZ)
        return -20000;
    // To the tile's middle, the short way around the world.
    const double count = double(1 << z);
    double dx = std::abs(double(x) + 0.5 - m_focusX);
    dx = std::min(dx, count - dx);
    const double dy = std::abs(double(y) + 0.5 - m_focusY);
    const bool inView = dx < m_focusHalfWidth + 0.5 && dy < m_focusHalfHeight + 0.5;
    // In sixteenths of a tile: whole tiles would tie the four around the middle of the view.
    return (inView ? 0 : -10000) - std::min(9999, int(std::hypot(dx, dy) * 16.0));
}

void MapTileProvider::clearMemoryCache() {
    {
        QMutexLocker locker(&m_mutex);
        m_memCache.clear();
    }
    if (m_basemap)
        m_basemap->unload();
}

int MapTileProvider::snapTilePixels(const QSize &requestedSize) {
    const int req = std::max(requestedSize.width(), requestedSize.height());
    if (req <= 0)
        return Basemap::kDefaultTilePixels;
    if (req <= 288)
        return 256;
    if (req <= 448)
        return 384;
    if (req <= 640)
        return 512;
    if (req <= 896)
        return 768;
    return 1024;
}

MapTileProvider::TileCoord MapTileProvider::parseTileId(const QString &id) {
    TileCoord out;
    const QString clean = id.section(QLatin1Char('?'), 0, 0);
    const QStringList parts = clean.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.size() != 4)
        return out;
    const QString style = parts.at(0);
    if (style != QLatin1String("light") && style != QLatin1String("dark"))
        return out;
    bool okZ = false, okX = false, okY = false;
    const int z = parts.at(1).toInt(&okZ);
    const int x = parts.at(2).toInt(&okX);
    const int y = parts.at(3).toInt(&okY);
    if (!okZ || !okX || !okY || z < kMinTileZoom || z > kMaxTileZoom)
        return out;
    const int maxCoord = 1 << z;
    if (x < 0 || x >= maxCoord || y < 0 || y >= maxCoord)
        return out;
    out.style = style;
    out.z = z;
    out.x = x;
    out.y = y;
    out.valid = true;
    return out;
}

QQuickImageResponse *MapTileProvider::requestImageResponse(const QString &id, const QSize &requestedSize) {
    const TileCoord coord = parseTileId(id);
    const int pixelSize = snapTilePixels(requestedSize);
    const QString key = coord.valid
        ? QStringLiteral("%1:%2/%3/%4/%5").arg(pixelSize).arg(coord.style).arg(coord.z).arg(coord.x).arg(coord.y)
        : id;
    auto *resp = new MapTileResponse(this, key);

    {
        QMutexLocker locker(&m_mutex);
        if (!coord.valid || m_stopping.load()) {
            locker.unlock();
            QMetaObject::invokeMethod(resp, [resp] { resp->finishEmpty(); }, Qt::QueuedConnection);
            return resp;
        }
        if (const QImage *cached = m_memCache.object(key)) {
            QImage copy = *cached;
            locker.unlock();
            QMetaObject::invokeMethod(
                resp, [resp, img = std::move(copy)]() mutable { resp->finishWithImage(std::move(img)); },
                Qt::QueuedConnection);
            return resp;
        }
        auto &waiters = m_waiters[key];
        const bool alreadyPending = !waiters.isEmpty();
        waiters.append(resp);
        // Still waiting from an image that has gone since: it is drawn for this one.
        if (alreadyPending
            || std::any_of(m_pending.cbegin(), m_pending.cend(), [&](const PendingTile &t) { return t.key == key; }))
            return resp;
        m_pending.push_back({key, coord, pixelSize});
        m_renderPool.start([this] { renderNext(); });
    }

    return resp;
}

void MapTileProvider::renderNext() {
    PendingTile next;
    {
        QMutexLocker locker(&m_mutex);
        if (m_stopping.load())
            return;
        int best = -1;
        int bestPriority = 0;
        for (int i = 0; i < m_pending.size();) {
            const PendingTile &tile = m_pending.at(i);
            if (!m_waiters.contains(tile.key)) { // no image wants it any more
                m_pending.removeAt(i);
                continue;
            }
            const int priority = priorityLocked(tile.coord.z, tile.coord.x, tile.coord.y);
            if (best < 0 || priority > bestPriority) {
                best = i;
                bestPriority = priority;
            }
            ++i;
        }
        if (best < 0)
            return;
        next = m_pending.takeAt(best);
    }
    QImage rendered;
    if (m_basemap)
        rendered = m_basemap->renderTile(next.coord.style, next.coord.z, next.coord.x, next.coord.y, next.pixelSize);
    deliverTile(next.key, rendered);
}

void MapTileProvider::detachWaiter(const QString &key, MapTileResponse *response) {
    QMutexLocker locker(&m_mutex);
    auto it = m_waiters.find(key);
    if (it == m_waiters.end())
        return;
    it->removeAll(response);
    if (it->isEmpty())
        m_waiters.erase(it);
}

void MapTileProvider::deliverTile(const QString &key, const QImage &image) {
    // Post under the lock. The reader thread owns and deletes responses, and a waiting one
    // calls detachWaiter() first, so it can't be destroyed between the lookup and the post
    // (#115). Once posted, the event dies with its receiver.
    QMutexLocker locker(&m_mutex);
    if (!image.isNull()) {
        const qint64 cost = qMax<qint64>(1, image.sizeInBytes());
        m_memCache.insert(key, new QImage(image), int(qMin<qint64>(cost, m_memCacheBudget)));
    }
    const QList<MapTileResponse *> targets = m_waiters.take(key);
    for (MapTileResponse *resp : targets) {
        QMetaObject::invokeMethod(
            resp,
            [resp, image] {
                if (!image.isNull())
                    resp->finishWithImage(image);
                else
                    resp->finishEmpty();
            },
            Qt::QueuedConnection);
    }
}

} // namespace chitra
