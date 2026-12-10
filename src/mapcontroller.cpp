#include "mapcontroller.h"

#include <QDateTime>
#include <QDir>
#include <QEventLoopLocker>
#include <QHash>
#include <QLocale>
#include <QMetaObject>
#include <QPointer>
#include <QSettings>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <cmath>

#include "catalogdb.h"
#include "maptileprovider.h"

namespace chitra {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMaxMercatorLat = 85.05112877980659;
constexpr int kMaxDrawerPhotos = 400;

struct CellKey {
    int cx = 0;
    int cy = 0;
    bool operator==(const CellKey &o) const { return cx == o.cx && cy == o.cy; }
};

size_t qHash(const CellKey &k, size_t seed = 0) {
    return ::qHash((quint64(quint32(k.cx)) << 32) | quint64(quint32(k.cy)), seed);
}

double clampLat(double lat) {
    return std::clamp(lat, -kMaxMercatorLat, kMaxMercatorLat);
}

} // namespace

MapController::MapController(const QString &dbPath,
                             const QString &dataDir,
                             QThreadPool *ioPool,
                             bool offline,
                             QObject *parent)
    : QObject(parent),
      m_dbPath(dbPath),
      m_dataDir(dataDir),
      m_ioPool(ioPool),
      m_offline(offline) {
    QSettings settings(QDir(m_dataDir).filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    // Map tiles are enabled by default (user decision), unless running offline.
    m_tilesEnabled = !m_offline && settings.value(QStringLiteral("map/tiles_enabled"), true).toBool();
}

MapController::~MapController() {
    m_loadGen.fetch_add(1);
}

void MapController::setTileProvider(MapTileProvider *provider) {
    m_tileProvider = provider;
    if (m_tileProvider)
        m_tileProvider->setTilesEnabled(m_tilesEnabled);
    emit tilesEnabledChanged();
}

bool MapController::hasCustomTileSource() const {
    return m_tileProvider && m_tileProvider->hasCustomUrlTemplate();
}

double MapController::lonToWorldX(double lon) {
    return (wrapLon(lon) + 180.0) / 360.0;
}

double MapController::latToWorldY(double lat) {
    const double rad = clampLat(lat) * kPi / 180.0;
    const double s = std::sin(rad);
    return 0.5 - std::log((1.0 + s) / (1.0 - s)) / (4.0 * kPi);
}

double MapController::worldXToLon(double wx) {
    double wrapped = std::fmod(wx, 1.0);
    if (wrapped < 0.0)
        wrapped += 1.0;
    return wrapped * 360.0 - 180.0;
}

double MapController::worldYToLat(double wy) {
    const double clamped = std::clamp(wy, 0.0, 1.0);
    const double n = kPi * (1.0 - 2.0 * clamped);
    return std::atan(std::sinh(n)) * 180.0 / kPi;
}

double MapController::wrapLon(double lon) {
    double r = std::fmod(lon + 180.0, 360.0);
    if (r < 0.0)
        r += 360.0;
    return r - 180.0;
}

void MapController::setViewportWidth(double w) {
    const double clamped = std::max(100.0, w);
    if (std::abs(m_viewportWidth - clamped) < 0.5)
        return;
    m_viewportWidth = clamped;
    recomputeViewport();
}

void MapController::setViewportHeight(double h) {
    const double clamped = std::max(100.0, h);
    if (std::abs(m_viewportHeight - clamped) < 0.5)
        return;
    m_viewportHeight = clamped;
    recomputeViewport();
}

void MapController::setTilesEnabled(bool enabled) {
    const bool effective = !m_offline && enabled;
    if (m_tilesEnabled == effective)
        return;
    m_tilesEnabled = effective;
    ++m_tileRevision;
    if (m_tileProvider)
        m_tileProvider->setTilesEnabled(m_tilesEnabled);
    if (!m_dataDir.isEmpty()) {
        QSettings settings(QDir(m_dataDir).filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
        settings.setValue(QStringLiteral("map/tiles_enabled"), enabled);
    }
    emit tilesEnabledChanged();
    recomputeTiles();
    emit viewportChanged();
}

void MapController::loadFromCatalog(bool includeLocal, bool autoFit) {
    const int gen = m_loadGen.fetch_add(1) + 1;
    if (!m_loading) {
        m_loading = true;
        emit dataChanged();
    }
    if (!m_ioPool) {
        CatalogDb db(m_dbPath);
        QVector<GeoAsset> loaded;
        if (db.open())
            loaded = db.loadGeoAssets(includeLocal);
        applyLoadedAssets(std::move(loaded), autoFit);
        return;
    }

    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<MapController> self(this);
    const QString dbPath = m_dbPath;
    m_ioPool->start([self, locker, dbPath, includeLocal, autoFit, gen] {
        if (!self || self->m_loadGen.load() != gen)
            return;
        CatalogDb db(dbPath);
        QVector<GeoAsset> loaded;
        if (db.open())
            loaded = db.loadGeoAssets(includeLocal);
        QMetaObject::invokeMethod(
            self.data(),
            [self, locker, loaded = std::move(loaded), autoFit, gen]() mutable {
                if (!self || self->m_loadGen.load() != gen)
                    return;
                self->applyLoadedAssets(std::move(loaded), autoFit);
            },
            Qt::QueuedConnection);
    });
}

void MapController::setGeoAssetsForTest(QVector<GeoAsset> assets, bool autoFit) {
    m_loadGen.fetch_add(1);
    applyLoadedAssets(std::move(assets), autoFit);
}

void MapController::applyLoadedAssets(QVector<GeoAsset> assets, bool autoFit) {
    m_loading = false;
    m_points.clear();
    m_points.reserve(assets.size());
    for (GeoAsset &a : assets) {
        if (!std::isfinite(a.latitude) || !std::isfinite(a.longitude))
            continue;
        IndexedPoint p;
        p.worldX = lonToWorldX(a.longitude);
        p.worldY = latToWorldY(a.latitude);
        p.asset = std::move(a);
        m_points.push_back(std::move(p));
    }

    if (autoFit && !m_hasFittedOnce && !m_points.isEmpty()) {
        m_hasFittedOnce = true;
        fitAllPhotos();
    } else {
        recomputeViewport();
    }
    emit dataChanged();
}

void MapController::clear() {
    m_loadGen.fetch_add(1);
    if (m_tileProvider)
        m_tileProvider->clearMemoryCache();
    if (m_points.isEmpty() && m_clusters.isEmpty() && !m_drawerOpen && !m_loading && m_visibleTiles.isEmpty())
        return;
    m_loading = false;
    m_points.clear();
    m_points.squeeze();
    m_clusters.clear();
    m_clustersList.clear();
    m_visibleTiles.clear();
    m_visiblePhotoCount = 0;
    m_hasFittedOnce = false;
    closeDrawer();
    emit dataChanged();
    emit clustersChanged();
    emit viewportChanged();
}

void MapController::panByPixels(double dx, double dy) {
    const double worldPx = kTileSizePx * std::pow(2.0, m_zoom);
    if (worldPx <= 0.0)
        return;
    const double cx = lonToWorldX(m_centerLon) - dx / worldPx;
    const double cy = std::clamp(latToWorldY(m_centerLat) - dy / worldPx, 0.02, 0.98);
    m_centerLon = worldXToLon(cx);
    m_centerLat = worldYToLat(cy);
    recomputeViewport();
}

void MapController::zoomAt(double deltaZoom, double anchorX, double anchorY) {
    const double nextZoom = std::clamp(m_zoom + deltaZoom, kMinZoom, kMaxZoom);
    if (std::abs(nextZoom - m_zoom) < 1e-6)
        return;

    const double oldWorldPx = kTileSizePx * std::pow(2.0, m_zoom);
    const double newWorldPx = kTileSizePx * std::pow(2.0, nextZoom);

    const double offsetX = anchorX - m_viewportWidth * 0.5;
    const double offsetY = anchorY - m_viewportHeight * 0.5;

    const double anchorWorldX = lonToWorldX(m_centerLon) + offsetX / oldWorldPx;
    const double anchorWorldY = std::clamp(latToWorldY(m_centerLat) + offsetY / oldWorldPx, 0.001, 0.999);

    const double newCenterWorldX = anchorWorldX - offsetX / newWorldPx;
    const double newCenterWorldY = std::clamp(anchorWorldY - offsetY / newWorldPx, 0.02, 0.98);

    m_zoom = nextZoom;
    m_centerLon = worldXToLon(newCenterWorldX);
    m_centerLat = worldYToLat(newCenterWorldY);
    recomputeViewport();
}

void MapController::zoomIn() {
    zoomAt(1.0, m_viewportWidth * 0.5, m_viewportHeight * 0.5);
}

void MapController::zoomOut() {
    zoomAt(-1.0, m_viewportWidth * 0.5, m_viewportHeight * 0.5);
}

void MapController::setCenterAndZoom(double lat, double lon, double zoom) {
    m_centerLat = std::clamp(lat, -82.0, 82.0);
    m_centerLon = wrapLon(lon);
    m_zoom = std::clamp(zoom, kMinZoom, kMaxZoom);
    recomputeViewport();
}

void MapController::fitAllPhotos() {
    if (m_points.isEmpty()) {
        setCenterAndZoom(20.0, 0.0, 2.5);
        return;
    }
    double minLat = 90.0, maxLat = -90.0;
    double minLon = 180.0, maxLon = -180.0;
    for (const IndexedPoint &p : m_points) {
        minLat = std::min(minLat, p.asset.latitude);
        maxLat = std::max(maxLat, p.asset.latitude);
        minLon = std::min(minLon, p.asset.longitude);
        maxLon = std::max(maxLon, p.asset.longitude);
    }
    fitBounds(minLat, maxLat, minLon, maxLon);
}

void MapController::fitBounds(double minLat, double maxLat, double minLon, double maxLon) {
    // Keep pins comfortably inside the map viewport and clear of the floating zoom controls.
    const double padW = std::max(120.0, m_viewportWidth - 220.0);
    const double padH = std::max(120.0, m_viewportHeight - 220.0);

    const double x0 = lonToWorldX(minLon);
    const double x1 = lonToWorldX(maxLon);
    const double y0 = latToWorldY(maxLat); // smaller y = further north
    const double y1 = latToWorldY(minLat);

    const double dx = std::abs(x1 - x0);
    const double dy = std::abs(y1 - y0);

    double targetZoom = 14.5;
    if (dx > 1e-6 || dy > 1e-6) {
        double zx = (dx > 1e-7) ? std::log2(padW / (kTileSizePx * dx)) : kMaxZoom;
        double zy = (dy > 1e-7) ? std::log2(padH / (kTileSizePx * dy)) : kMaxZoom;
        targetZoom = std::clamp(std::min(zx, zy), kMinZoom, 16.0);
    }

    const double midY = (y0 + y1) * 0.5;
    const double midX = (x0 + x1) * 0.5;
    m_centerLat = std::clamp(worldYToLat(midY), -82.0, 82.0);
    m_centerLon = worldXToLon(midX);
    m_zoom = targetZoom;
    recomputeViewport();
}

void MapController::recomputeViewport() {
    recomputeTiles();
    recomputeClusters();
    emit viewportChanged();
}

void MapController::recomputeTiles() {
    QVariantList tiles;
    const int tileZ = std::clamp(int(std::floor(m_zoom)), 1, 18);
    const double scale = std::pow(2.0, m_zoom - double(tileZ));
    const double drawTileSize = kTileSizePx * scale;
    const int numTiles = 1 << tileZ;
    const double worldPx = kTileSizePx * std::pow(2.0, m_zoom);

    const double centerPxX = lonToWorldX(m_centerLon) * worldPx;
    const double centerPxY = latToWorldY(m_centerLat) * worldPx;
    const double originPxX = centerPxX - m_viewportWidth * 0.5;
    const double originPxY = centerPxY - m_viewportHeight * 0.5;

    const int minTx = int(std::floor(originPxX / drawTileSize)) - 1;
    const int maxTx = int(std::floor((originPxX + m_viewportWidth) / drawTileSize)) + 1;
    const int minTy = std::max(0, int(std::floor(originPxY / drawTileSize)) - 1);
    const int maxTy = std::min(numTiles - 1, int(std::floor((originPxY + m_viewportHeight) / drawTileSize)) + 1);

    for (int ty = minTy; ty <= maxTy; ++ty) {
        const double sy = ty * drawTileSize - originPxY;
        for (int tx = minTx; tx <= maxTx; ++tx) {
            int wrappedX = tx % numTiles;
            if (wrappedX < 0)
                wrappedX += numTiles;
            const double sx = tx * drawTileSize - originPxX;
            tiles.push_back(QVariantMap{
                {QStringLiteral("z"), tileZ},
                {QStringLiteral("x"), wrappedX},
                {QStringLiteral("y"), ty},
                {QStringLiteral("screenX"), sx},
                {QStringLiteral("screenY"), sy},
                {QStringLiteral("tileSize"), drawTileSize},
                {QStringLiteral("tileKey"), QStringLiteral("%1/%2/%3/%4").arg(tileZ).arg(tx).arg(wrappedX).arg(ty)},
            });
        }
    }
    m_visibleTiles = std::move(tiles);
}

QString MapController::thumbUrlForAsset(const GeoAsset &asset) {
    const QString key = QString::fromUtf8(QUrl::toPercentEncoding(asset.compositeKey()));
    return QStringLiteral("image://chitra/thumb/") + key;
}

void MapController::recomputeClusters() {
    m_clusters.clear();
    m_clustersList.clear();
    m_visiblePhotoCount = 0;

    if (m_points.isEmpty() || m_viewportWidth <= 0.0 || m_viewportHeight <= 0.0) {
        emit clustersChanged();
        return;
    }

    const double worldPx = kTileSizePx * std::pow(2.0, m_zoom);
    const double centerWX = lonToWorldX(m_centerLon);
    const double centerWY = latToWorldY(m_centerLat);
    const double halfW = m_viewportWidth * 0.5;
    const double halfH = m_viewportHeight * 0.5;
    const double pad = 56.0;

    struct Bucket {
        double sumSX = 0.0;
        double sumSY = 0.0;
        double sumLat = 0.0;
        double sumLon = 0.0;
        double minLat = 90.0;
        double maxLat = -90.0;
        double minLon = 180.0;
        double maxLon = -180.0;
        QVector<int> indices;
    };

    QHash<CellKey, int> cellToBucket;
    QVector<Bucket> buckets;
    buckets.reserve(96);

    for (int i = 0; i < m_points.size(); ++i) {
        const IndexedPoint &p = m_points.at(i);
        double dxWorld = p.worldX - centerWX;
        // Shortest horizontal wrap around the antimeridian.
        if (dxWorld > 0.5)
            dxWorld -= 1.0;
        else if (dxWorld < -0.5)
            dxWorld += 1.0;

        const double sx = halfW + dxWorld * worldPx;
        const double sy = halfH + (p.worldY - centerWY) * worldPx;
        if (sx < -pad || sx > m_viewportWidth + pad || sy < -pad || sy > m_viewportHeight + pad)
            continue;

        if (sx >= 0.0 && sx <= m_viewportWidth && sy >= 0.0 && sy <= m_viewportHeight)
            ++m_visiblePhotoCount;

        const CellKey ck{int(std::floor(sx / kClusterCellPx)), int(std::floor(sy / kClusterCellPx))};
        auto it = cellToBucket.find(ck);
        int bIdx = -1;
        if (it == cellToBucket.end()) {
            bIdx = int(buckets.size());
            cellToBucket.insert(ck, bIdx);
            buckets.push_back(Bucket{});
        } else {
            bIdx = it.value();
        }
        Bucket &b = buckets[bIdx];
        b.sumSX += sx;
        b.sumSY += sy;
        b.sumLat += p.asset.latitude;
        b.sumLon += p.asset.longitude;
        b.minLat = std::min(b.minLat, p.asset.latitude);
        b.maxLat = std::max(b.maxLat, p.asset.latitude);
        b.minLon = std::min(b.minLon, p.asset.longitude);
        b.maxLon = std::max(b.maxLon, p.asset.longitude);
        b.indices.push_back(i);
    }

    // Sort buckets largest-first so prominent clusters anchor nearby smaller ones during merge.
    QVector<int> order(buckets.size());
    for (int i = 0; i < buckets.size(); ++i)
        order[i] = i;
    std::sort(order.begin(), order.end(), [&buckets](int a, int b) {
        return buckets.at(a).indices.size() > buckets.at(b).indices.size();
    });

    const double sepSq = kMinPinSeparationPx * kMinPinSeparationPx;
    QVector<Bucket> merged;
    merged.reserve(buckets.size());

    for (int idx : order) {
        Bucket &cand = buckets[idx];
        const double cx = cand.sumSX / double(cand.indices.size());
        const double cy = cand.sumSY / double(cand.indices.size());

        int targetIdx = -1;
        for (int j = 0; j < merged.size(); ++j) {
            const Bucket &m = merged.at(j);
            const double mx = m.sumSX / double(m.indices.size());
            const double my = m.sumSY / double(m.indices.size());
            const double ddx = cx - mx;
            const double ddy = cy - my;
            if (ddx * ddx + ddy * ddy < sepSq) {
                targetIdx = j;
                break;
            }
        }
        if (targetIdx < 0) {
            merged.push_back(std::move(cand));
        } else {
            Bucket &dst = merged[targetIdx];
            dst.sumSX += cand.sumSX;
            dst.sumSY += cand.sumSY;
            dst.sumLat += cand.sumLat;
            dst.sumLon += cand.sumLon;
            dst.minLat = std::min(dst.minLat, cand.minLat);
            dst.maxLat = std::max(dst.maxLat, cand.maxLat);
            dst.minLon = std::min(dst.minLon, cand.minLon);
            dst.maxLon = std::max(dst.maxLon, cand.maxLon);
            dst.indices.append(cand.indices);
            // Keep cover photo (indices[0]) as the newest asset in the merged cluster.
            if (cand.indices.first() < dst.indices.first())
                std::swap(dst.indices[0], dst.indices[dst.indices.size() - cand.indices.size()]);
        }
    }

    m_clusters.reserve(merged.size());
    QStringList coverKeys;
    coverKeys.reserve(merged.size());

    for (int i = 0; i < merged.size(); ++i) {
        Bucket &b = merged[i];
        const double cnt = double(b.indices.size());
        Cluster c;
        c.screenX = b.sumSX / cnt;
        c.screenY = b.sumSY / cnt;
        c.lat = b.sumLat / cnt;
        c.lon = b.sumLon / cnt;
        c.minLat = b.minLat;
        c.maxLat = b.maxLat;
        c.minLon = b.minLon;
        c.maxLon = b.maxLon;
        c.pointIndices = std::move(b.indices);

        const GeoAsset &cover = m_points.at(c.pointIndices.first()).asset;
        const QString coverKey = cover.compositeKey();
        coverKeys.push_back(coverKey);

        m_clustersList.push_back(QVariantMap{
            {QStringLiteral("clusterIndex"), i},
            {QStringLiteral("lat"), c.lat},
            {QStringLiteral("lon"), c.lon},
            {QStringLiteral("x"), c.screenX},
            {QStringLiteral("y"), c.screenY},
            {QStringLiteral("count"), int(c.pointIndices.size())},
            {QStringLiteral("isSingle"), c.pointIndices.size() == 1},
            {QStringLiteral("coverKey"), coverKey},
            {QStringLiteral("coverThumbUrl"), thumbUrlForAsset(cover)},
            {QStringLiteral("coverFilename"), cover.filename},
            {QStringLiteral("isVideo"), cover.isVideo()},
            {QStringLiteral("isLivePhoto"), cover.isLivePhoto()},
            {QStringLiteral("minLat"), c.minLat},
            {QStringLiteral("maxLat"), c.maxLat},
            {QStringLiteral("minLon"), c.minLon},
            {QStringLiteral("maxLon"), c.maxLon},
            {QStringLiteral("selected"), m_drawerOpen && !m_selectedClusterCoverKey.isEmpty() && coverKey == m_selectedClusterCoverKey},
        });
        m_clusters.push_back(std::move(c));
    }

    emit clustersChanged();
    if (!coverKeys.isEmpty())
        emit mapThumbnailsNeeded(coverKeys);
}

QVariantMap MapController::pointToDrawerVariant(int pointIndex) const {
    const GeoAsset &a = m_points.at(pointIndex).asset;
    QString dateText;
    if (a.captureEpochMs > 0)
        dateText = QLocale().toString(QDateTime::fromMSecsSinceEpoch(a.captureEpochMs).date(), QLocale::ShortFormat);
    return QVariantMap{
        {QStringLiteral("compositeKey"), a.compositeKey()},
        {QStringLiteral("thumbUrl"), thumbUrlForAsset(a)},
        {QStringLiteral("filename"), a.filename},
        {QStringLiteral("dateText"), dateText},
        {QStringLiteral("isVideo"), a.isVideo()},
        {QStringLiteral("isLivePhoto"), a.isLivePhoto()},
        {QStringLiteral("isFavorite"), a.isFavorite()},
        {QStringLiteral("lat"), a.latitude},
        {QStringLiteral("lon"), a.longitude},
    };
}

void MapController::openDrawerWithIndices(const QVector<int> &indices, const QString &title) {
    QVector<int> sorted = indices;
    std::sort(sorted.begin(), sorted.end()); // m_points is already ordered newest-first

    m_drawerKeys.clear();
    m_drawerPhotos.clear();
    const int limit = std::min(int(sorted.size()), kMaxDrawerPhotos);
    m_drawerKeys.reserve(limit);
    m_drawerPhotos.reserve(limit);
    for (int i = 0; i < limit; ++i) {
        const int ptIdx = sorted.at(i);
        m_drawerKeys.push_back(m_points.at(ptIdx).asset.compositeKey());
        m_drawerPhotos.push_back(pointToDrawerVariant(ptIdx));
    }
    m_drawerTitle = title;
    m_drawerOpen = !m_drawerKeys.isEmpty();
    emit drawerChanged();
    if (!m_drawerKeys.isEmpty())
        emit mapThumbnailsNeeded(m_drawerKeys.mid(0, std::min(int(m_drawerKeys.size()), 40)));
}

void MapController::activateCluster(int clusterIndex) {
    if (clusterIndex < 0 || clusterIndex >= m_clusters.size())
        return;

    const Cluster cluster = m_clusters.at(clusterIndex);
    if (cluster.pointIndices.isEmpty())
        return;

    // Single photo pin: open directly in the full-screen viewer!
    if (cluster.pointIndices.size() == 1) {
        const QString clickedKey = m_points.at(cluster.pointIndices.first()).asset.compositeKey();
        QStringList navKeys;
        navKeys.reserve(m_clusters.size());
        int startIdx = 0;
        for (const Cluster &c : m_clusters) {
            if (c.pointIndices.size() == 1) {
                const QString k = m_points.at(c.pointIndices.first()).asset.compositeKey();
                if (k == clickedKey)
                    startIdx = int(navKeys.size());
                navKeys.push_back(k);
            }
        }
        if (navKeys.isEmpty())
            navKeys.push_back(clickedKey);
        emit openViewerRequested(navKeys, startIdx);
        return;
    }

    // Multi-photo cluster: open its photo tray AND zoom in if spread across distinct places.
    m_selectedClusterCoverKey = m_points.at(cluster.pointIndices.first()).asset.compositeKey();
    const double latSpan = cluster.maxLat - cluster.minLat;
    const double lonSpan = cluster.maxLon - cluster.minLon;
    const bool canExpand = (latSpan > 0.0005 || lonSpan > 0.0005) && m_zoom < 15.5;

    openDrawerWithIndices(cluster.pointIndices, tr("%Ln photos", "", int(cluster.pointIndices.size())));

    if (canExpand) {
        fitBounds(cluster.minLat, cluster.maxLat, cluster.minLon, cluster.maxLon);
    } else {
        recomputeClusters();
    }
}

void MapController::openVisiblePhotosDrawer() {
    if (m_clusters.isEmpty())
        return;
    QVector<int> allVisible;
    for (const Cluster &c : m_clusters)
        allVisible.append(c.pointIndices);
    m_selectedClusterCoverKey.clear();
    openDrawerWithIndices(allVisible, tr("%Ln photos in view", "", int(allVisible.size())));
}

void MapController::closeDrawer() {
    if (!m_drawerOpen && m_drawerKeys.isEmpty())
        return;
    m_drawerOpen = false;
    m_drawerTitle.clear();
    m_drawerKeys.clear();
    m_drawerPhotos.clear();
    m_selectedClusterCoverKey.clear();
    emit drawerChanged();
    recomputeClusters();
}

void MapController::openDrawerPhoto(int index) {
    if (index < 0 || index >= m_drawerKeys.size())
        return;
    emit openViewerRequested(m_drawerKeys, index);
}

QStringList MapController::visibleCoverKeys() const {
    QStringList out;
    out.reserve(m_clusters.size());
    for (const Cluster &c : m_clusters) {
        if (!c.pointIndices.isEmpty())
            out.push_back(m_points.at(c.pointIndices.first()).asset.compositeKey());
    }
    return out;
}

} // namespace chitra
