#include "mapcontroller.h"

#include "basemap.h"
#include "translator.h"
#include "catalogdb.h"
#include "heropicker.h"
#include "indexreader.h"
#include "maptileprovider.h"
#include "placedata.h"
#include "regions.h"

#include <QDateTime>
#include <QEventLoopLocker>
#include <QFileInfo>
#include <QHash>
#include <QLocale>
#include <QMetaObject>
#include <QPointer>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <memory>

namespace chitra {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMaxMercatorLat = 85.05112878;
constexpr int kMaxDrawerPhotos = 160;

struct CellKey {
    int gx = 0;
    int gy = 0;
    bool operator==(const CellKey &o) const { return gx == o.gx && gy == o.gy; }
};

size_t qHash(const CellKey &k, size_t seed = 0) {
    return ::qHash((quint64(quint32(k.gx)) << 32) | quint32(k.gy), seed);
}

double clampLat(double lat) {
    return std::clamp(lat, -kMaxMercatorLat, kMaxMercatorLat);
}

// The day a photo was taken on where it was taken; this machine's day if the catalog has none.
QDate captureDay(const GeoAsset &a) {
    const QDate local(a.localDay / 10000, a.localDay / 100 % 100, a.localDay % 100);
    if (a.localDay > 0 && local.isValid())
        return local;
    return a.captureEpochMs > 0 ? QDateTime::fromMSecsSinceEpoch(a.captureEpochMs).date() : QDate();
}

} // namespace

// ---------------------------------------------------------------------------
// MapTileModel

MapTileModel::MapTileModel(QObject *parent)
    : QAbstractListModel(parent) {}

int MapTileModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : int(m_tiles.size());
}

QVariant MapTileModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_tiles.size())
        return QVariant();
    const MapTileEntry &t = m_tiles.at(index.row());
    switch (role) {
    case ZRole: return t.z;
    case XRole: return t.x;
    case YRole: return t.y;
    case ScreenXRole: return t.screenX;
    case ScreenYRole: return t.screenY;
    case TileSizeRole: return t.tileSize;
    case TileKeyRole: return t.tileKey;
    case RetainedRole: return t.retained;
    default: return QVariant();
    }
}

QHash<int, QByteArray> MapTileModel::roleNames() const {
    return {
        {ZRole, "tileZ"},
        {XRole, "tileX"},
        {YRole, "tileY"},
        {ScreenXRole, "screenX"},
        {ScreenYRole, "screenY"},
        {TileSizeRole, "tileSize"},
        {TileKeyRole, "tileKey"},
        {RetainedRole, "tileRetained"},
    };
}

void MapTileModel::syncTiles(QVector<MapTileEntry> nextTiles) {
    if (nextTiles.isEmpty()) {
        clear();
        return;
    }

    QHash<QString, int> nextIndex;
    nextIndex.reserve(nextTiles.size());
    for (int i = 0; i < nextTiles.size(); ++i)
        nextIndex.insert(nextTiles.at(i).tileKey, i);

    // 1. Remove tiles no longer in the viewport (iterate backwards to preserve indices).
    for (int i = int(m_tiles.size()) - 1; i >= 0; --i) {
        if (!nextIndex.contains(m_tiles.at(i).tileKey)) {
            beginRemoveRows(QModelIndex(), i, i);
            m_tiles.removeAt(i);
            endRemoveRows();
        }
    }

    // 2. Update screen positions of surviving tiles in place (zero delegate destruction!).
    QSet<QString> present;
    present.reserve(m_tiles.size());
    int firstChanged = -1;
    int lastChanged = -1;
    for (int i = 0; i < m_tiles.size(); ++i) {
        const auto it = nextIndex.constFind(m_tiles.at(i).tileKey);
        present.insert(m_tiles.at(i).tileKey);
        if (it == nextIndex.constEnd())
            continue;
        const MapTileEntry &src = nextTiles.at(it.value());
        MapTileEntry &dst = m_tiles[i];
        if (std::abs(dst.screenX - src.screenX) > 0.05
            || std::abs(dst.screenY - src.screenY) > 0.05
            || std::abs(dst.tileSize - src.tileSize) > 0.05
            || dst.retained != src.retained) {
            dst.screenX = src.screenX;
            dst.screenY = src.screenY;
            dst.tileSize = src.tileSize;
            dst.retained = src.retained;
            if (firstChanged < 0)
                firstChanged = i;
            lastChanged = i;
        }
    }
    if (firstChanged >= 0) {
        emit dataChanged(index(firstChanged), index(lastChanged),
                         {ScreenXRole, ScreenYRole, TileSizeRole, RetainedRole});
    }

    // 3. Append newly visible tiles in one batch.
    QVector<MapTileEntry> toAdd;
    for (const MapTileEntry &entry : nextTiles) {
        if (!present.contains(entry.tileKey))
            toAdd.push_back(entry);
    }
    if (!toAdd.isEmpty()) {
        const int start = int(m_tiles.size());
        beginInsertRows(QModelIndex(), start, start + int(toAdd.size()) - 1);
        for (MapTileEntry &e : toAdd)
            m_tiles.push_back(std::move(e));
        endInsertRows();
    }
}

void MapTileModel::clear() {
    if (m_tiles.isEmpty())
        return;
    beginRemoveRows(QModelIndex(), 0, int(m_tiles.size()) - 1);
    m_tiles.clear();
    endRemoveRows();
}

// ---------------------------------------------------------------------------
// MapLabelModel

MapLabelModel::MapLabelModel(QObject *parent)
    : QAbstractListModel(parent) {}

int MapLabelModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : int(m_labels.size());
}

QVariant MapLabelModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_labels.size())
        return QVariant();
    const MapLabelEntry &l = m_labels.at(index.row());
    switch (role) {
    case KindRole: return l.kind;
    case SizeClassRole: return l.sizeClass;
    case ScreenXRole: return l.screenX;
    case ScreenYRole: return l.screenY;
    case TextRole: return l.text;
    default: return QVariant();
    }
}

QHash<int, QByteArray> MapLabelModel::roleNames() const {
    return {
        {KindRole, "labelKind"},
        {SizeClassRole, "labelSize"},
        {ScreenXRole, "screenX"},
        {ScreenYRole, "screenY"},
        {TextRole, "labelText"},
    };
}

void MapLabelModel::syncLabels(QVector<MapLabelEntry> nextLabels) {
    if (nextLabels.isEmpty()) {
        clear();
        return;
    }

    QHash<QString, int> nextIndex;
    nextIndex.reserve(nextLabels.size());
    for (int i = 0; i < nextLabels.size(); ++i)
        nextIndex.insert(nextLabels.at(i).key, i);

    for (int i = int(m_labels.size()) - 1; i >= 0; --i) {
        if (!nextIndex.contains(m_labels.at(i).key)) {
            beginRemoveRows(QModelIndex(), i, i);
            m_labels.removeAt(i);
            endRemoveRows();
        }
    }

    QSet<QString> present;
    present.reserve(m_labels.size());
    int firstChanged = -1;
    int lastChanged = -1;
    for (int i = 0; i < m_labels.size(); ++i) {
        const auto it = nextIndex.constFind(m_labels.at(i).key);
        present.insert(m_labels.at(i).key);
        if (it == nextIndex.constEnd())
            continue;
        const MapLabelEntry &src = nextLabels.at(it.value());
        MapLabelEntry &dst = m_labels[i];
        if (std::abs(dst.screenX - src.screenX) > 0.25 || std::abs(dst.screenY - src.screenY) > 0.25) {
            dst.screenX = src.screenX;
            dst.screenY = src.screenY;
            if (firstChanged < 0)
                firstChanged = i;
            lastChanged = i;
        }
    }
    if (firstChanged >= 0)
        emit dataChanged(index(firstChanged), index(lastChanged), {ScreenXRole, ScreenYRole});

    QVector<MapLabelEntry> toAdd;
    for (const MapLabelEntry &e : nextLabels) {
        if (!present.contains(e.key))
            toAdd.push_back(e);
    }
    if (!toAdd.isEmpty()) {
        const int start = int(m_labels.size());
        beginInsertRows(QModelIndex(), start, start + int(toAdd.size()) - 1);
        for (MapLabelEntry &e : toAdd)
            m_labels.push_back(std::move(e));
        endInsertRows();
    }
}

void MapLabelModel::clear() {
    if (m_labels.isEmpty())
        return;
    beginRemoveRows(QModelIndex(), 0, int(m_labels.size()) - 1);
    m_labels.clear();
    endRemoveRows();
}

// ---------------------------------------------------------------------------
// MapController

MapController::MapController(const QString &dbPath,
                             QThreadPool *ioPool,
                             QObject *parent)
    : QObject(parent),
      m_dbPath(dbPath),
      m_ioPool(ioPool) {
    recomputeScaleBar();
}

MapController::~MapController() {
    m_loadGen.fetch_add(1);
}

void MapController::setTileProvider(MapTileProvider *provider) {
    m_tileProvider = provider;
    if (m_tileProvider) {
        m_tileProvider->setViewportPixels(int(std::ceil(m_viewportWidth * m_devicePixelRatio)),
                                          int(std::ceil(m_viewportHeight * m_devicePixelRatio)));
    }
}

Basemap *MapController::basemap() const {
    return m_tileProvider ? m_tileProvider->basemap() : nullptr;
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
    if (m_tileProvider) {
        m_tileProvider->setViewportPixels(int(std::ceil(m_viewportWidth * m_devicePixelRatio)),
                                          int(std::ceil(m_viewportHeight * m_devicePixelRatio)));
    }
    recomputeViewport();
}

void MapController::setViewportHeight(double h) {
    const double clamped = std::max(100.0, h);
    if (std::abs(m_viewportHeight - clamped) < 0.5)
        return;
    m_viewportHeight = clamped;
    if (m_tileProvider) {
        m_tileProvider->setViewportPixels(int(std::ceil(m_viewportWidth * m_devicePixelRatio)),
                                          int(std::ceil(m_viewportHeight * m_devicePixelRatio)));
    }
    recomputeViewport();
}

void MapController::setDisplayMetrics(double viewportWidth, double viewportHeight, double devicePixelRatio) {
    const double clampedW = std::max(100.0, viewportWidth);
    const double clampedH = std::max(100.0, viewportHeight);
    const double clampedDpr = std::clamp(devicePixelRatio, 1.0, 4.0);
    const bool sizeChanged = std::abs(m_viewportWidth - clampedW) >= 0.5
        || std::abs(m_viewportHeight - clampedH) >= 0.5;
    const bool dprChanged = std::abs(m_devicePixelRatio - clampedDpr) >= 0.01;
    m_viewportWidth = clampedW;
    m_viewportHeight = clampedH;
    m_devicePixelRatio = clampedDpr;
    if ((sizeChanged || dprChanged) && m_tileProvider) {
        m_tileProvider->setViewportPixels(int(std::ceil(m_viewportWidth * m_devicePixelRatio)),
                                          int(std::ceil(m_viewportHeight * m_devicePixelRatio)));
    }
    if (sizeChanged)
        recomputeViewport();
}

void MapController::setBottomInset(double inset) {
    const double clamped = std::max(0.0, inset);
    if (std::abs(m_bottomInset - clamped) < 0.5)
        return;
    m_bottomInset = clamped;
    emit bottomInsetChanged();
}

void MapController::loadFromCatalog(bool autoFit, Library library) {
    const int gen = m_loadGen.fetch_add(1) + 1;
    // Photos on the map stay as they are while the catalog does, and so does what is said of them.
    const qint64 shown = autoFit ? 0 : m_pointsRevision;
    if (shown == 0)
        setLoading(true);
    if (!m_ioPool) {
        CatalogDb db(m_dbPath);
        QVector<GeoAsset> loaded;
        if (db.openReadOnly())
            loaded = db.loadGeoAssets(db.effectiveLibrary(library));
        scoreCovers(loaded, QFileInfo(m_dbPath).path(), [] { return false; });
        applyLoadedAssets(std::move(loaded), autoFit);
        return;
    }

    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<MapController> self(this);
    const QString dbPath = m_dbPath;
    m_ioPool->start([self, locker, dbPath, autoFit, library, gen, shown, shownLibrary = m_pointsLibrary] {
        const auto onGui = [&](auto &&then) {
            QMetaObject::invokeMethod(
                self.data(),
                [self, locker, gen, then = std::forward<decltype(then)>(then)]() mutable {
                    if (self && self->m_loadGen.load() == gen)
                        then();
                },
                Qt::QueuedConnection);
        };
        if (!self || self->m_loadGen.load() != gen)
            return;
        CatalogDb db(dbPath);
        QVector<GeoAsset> loaded;
        qint64 revision = 0;
        Library read = library;
        if (db.openReadOnly()) {
            db.beginRead();
            read = db.effectiveLibrary(library);
            revision = db.revision();
            if (shown != 0 && revision == shown && read == shownLibrary) {
                onGui([self] { self->setLoading(false); }); // a load this one replaced may have set it
                return;
            }
            onGui([self] { self->setLoading(true); });
            loaded = db.loadGeoAssets(read);
            if (db.readFailed())
                revision = 0;
            db.endRead();
            scoreCovers(loaded, QFileInfo(dbPath).path(), [&] { return !self || self->m_loadGen.load() != gen; });
        }
        onGui([self, loaded = std::move(loaded), autoFit, revision, read]() mutable {
            self->applyLoadedAssets(std::move(loaded), autoFit);
            self->m_pointsRevision = revision;
            self->m_pointsLibrary = read;
        });
    });
}

void MapController::scoreCovers(QVector<GeoAsset> &assets, const QString &dataDir, const std::function<bool()> &stopped) {
    IndexReader index(dataDir);
    index.setStop(stopped);
    if (!assets.isEmpty() && index.open(false)) { // else the catalog's facts decide
        PhotoKeys photos;
        for (const GeoAsset &asset : std::as_const(assets))
            photos.add(asset.sourceId.toStdString(), asset.assetId.toStdString());
        std::vector<PhotoLook> looks;
        index.readLooks(photos, &looks);
        for (qsizetype i = 0; i < assets.size(); ++i)
            assets[i].look = looks[size_t(i)];
    }
    QHash<int, int> days;
    for (const GeoAsset &asset : std::as_const(assets))
        ++days[asset.localDay];
    for (GeoAsset &asset : assets) {
        CoverFacts facts;
        facts.flags = asset.flags;
        facts.dayCount = days.value(asset.localDay);
        facts.forPlace = true;
        facts.look = asset.look;
        asset.coverScore = qint16(coverScore(facts));
    }
}

void MapController::setLoading(bool loading) {
    if (std::exchange(m_loading, loading) != loading)
        emit dataChanged();
}

void MapController::setGeoAssetsForTest(QVector<GeoAsset> assets, bool autoFit) {
    m_loadGen.fetch_add(1);
    applyLoadedAssets(std::move(assets), autoFit);
}

void MapController::applyLoadedAssets(QVector<GeoAsset> assets, bool autoFit) {
    m_loading = false;
    m_pointsRevision = 0;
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
    m_regions.reset();
    if (m_tileProvider)
        m_tileProvider->clearMemoryCache();
    m_tileModel.clear();
    m_activeTiles.clear();
    m_retainedTiles.clear();
    m_labelModel.clear();
    if (m_points.isEmpty() && m_clusters.isEmpty() && !m_drawerOpen && !m_loading && m_visibleTiles.isEmpty())
        return;
    m_loading = false;
    m_pointsRevision = 0;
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
    const double cy = latToWorldY(m_centerLat) - dy / worldPx;
    m_centerLon = worldXToLon(cx);
    m_centerLat = worldYToLat(cy);
    recomputeViewport();
}

void MapController::zoomAt(double deltaZoom, double anchorX, double anchorY) {
    const double nextZoom = std::clamp(m_zoom + deltaZoom, minimumZoom(), kMaxZoom);
    if (std::abs(nextZoom - m_zoom) < 1e-6)
        return;

    const double oldWorldPx = kTileSizePx * std::pow(2.0, m_zoom);
    const double newWorldPx = kTileSizePx * std::pow(2.0, nextZoom);

    const double offsetX = anchorX - m_viewportWidth * 0.5;
    const double offsetY = anchorY - m_viewportHeight * 0.5;

    const double anchorWorldX = lonToWorldX(m_centerLon) + offsetX / oldWorldPx;
    const double anchorWorldY = std::clamp(latToWorldY(m_centerLat) + offsetY / oldWorldPx, 0.0, 1.0);

    const double newCenterWorldX = anchorWorldX - offsetX / newWorldPx;
    const double newCenterWorldY = anchorWorldY - offsetY / newWorldPx;

    m_zoom = nextZoom;
    m_centerLon = worldXToLon(newCenterWorldX);
    m_centerLat = worldYToLat(newCenterWorldY);
    recomputeViewport();
}

void MapController::zoomIn() {
    zoomAt(1.0, m_viewportWidth * 0.5, (m_viewportHeight - m_bottomInset) * 0.5);
}

void MapController::zoomOut() {
    zoomAt(-1.0, m_viewportWidth * 0.5, (m_viewportHeight - m_bottomInset) * 0.5);
}

void MapController::setCenterAndZoom(double lat, double lon, double zoom) {
    m_centerLat = clampLat(lat);
    m_centerLon = wrapLon(lon);
    m_zoom = std::clamp(zoom, minimumZoom(), kMaxZoom);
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
    // Keep pins comfortably inside the visible map area (above any open overlay drawer)
    // and clear of the floating zoom controls.
    const double usableH = std::max(140.0, m_viewportHeight - m_bottomInset);
    const double padW = std::max(120.0, m_viewportWidth - 200.0);
    const double padH = std::max(120.0, usableH - 160.0);

    const double x0 = lonToWorldX(minLon);
    const double x1 = lonToWorldX(maxLon);
    const double y0 = latToWorldY(maxLat); // smaller y = further north
    const double y1 = latToWorldY(minLat);

    const double dx = std::abs(x1 - x0);
    const double dy = std::abs(y1 - y0);

    const double maxFitZoom = kMaxZoom;
    double targetZoom = maxFitZoom;
    if (dx > 1e-6 || dy > 1e-6) {
        const double zx = (dx > 1e-7) ? std::log2(padW / (kTileSizePx * dx)) : maxFitZoom;
        const double zy = (dy > 1e-7) ? std::log2(padH / (kTileSizePx * dy)) : maxFitZoom;
        targetZoom = std::clamp(std::min(zx, zy), minimumZoom(), maxFitZoom);
    }

    const double worldPx = kTileSizePx * std::pow(2.0, targetZoom);
    // Offset map center downward by bottomInset/2 so the pins sit centered above the drawer!
    const double midY = (y0 + y1) * 0.5 + (m_bottomInset * 0.5) / worldPx;
    const double midX = (x0 + x1) * 0.5;
    m_centerLat = worldYToLat(midY);
    m_centerLon = worldXToLon(midX);
    m_zoom = targetZoom;
    recomputeViewport();
}

void MapController::recomputeViewport() {
    // At most one world's width is visible, including after a window resize.
    m_zoom = std::clamp(m_zoom, minimumZoom(), kMaxZoom);
    // Clamp the whole viewport inside the finite north/south Mercator extent.
    const double worldPx = kTileSizePx * std::pow(2.0, m_zoom);
    const double halfHeight = std::min(0.5, m_viewportHeight / (2.0 * worldPx));
    m_centerLat = worldYToLat(std::clamp(latToWorldY(m_centerLat), halfHeight, 1.0 - halfHeight));
    recomputeTiles();
    recomputeLabels();
    recomputeScaleBar();
    recomputeClusters();
    emit viewportChanged();
}

void MapController::recomputeLabels() {
    if (m_viewportWidth <= 0.0 || m_viewportHeight <= 0.0) {
        m_labelModel.clear();
        return;
    }
    Basemap *bm = basemap();
    if (!bm) {
        m_labelModel.clear();
        return;
    }

    const double worldPx = kTileSizePx * std::pow(2.0, m_zoom);
    const double centerWX = lonToWorldX(m_centerLon);
    const double centerWY = latToWorldY(m_centerLat);
    const QVector<Basemap::LabelItem> raw =
        bm->visibleLabels(centerWX, centerWY, m_zoom, m_viewportWidth, m_viewportHeight);

    const double halfW = (m_viewportWidth * 0.5 + 160.0) / worldPx;
    const int minCopy = int(std::floor(centerWX - halfW));
    const int maxCopy = int(std::ceil(centerWX + halfW));

    QVector<MapLabelEntry> entries;
    entries.reserve(raw.size());
    for (const Basemap::LabelItem &lbl : raw) {
        const double sy = m_viewportHeight * 0.5 + (lbl.worldY - centerWY) * worldPx;
        if (sy < -32.0 || sy > m_viewportHeight + 32.0)
            continue;
        QString text = lbl.name;
        if (lbl.kind == Basemap::LabelCountry || lbl.kind == Basemap::LabelState)
            text = text.toUpper();

        for (int copy = minCopy; copy <= maxCopy; ++copy) {
            const double sx = m_viewportWidth * 0.5 + ((lbl.worldX + double(copy)) - centerWX) * worldPx;
            if (sx < -140.0 || sx > m_viewportWidth + 140.0)
                continue;
            const QString key = QStringLiteral("%1:%2:%3:%4")
                                    .arg(lbl.kind)
                                    .arg(int(std::round(lbl.worldX * 100000.0)))
                                    .arg(copy)
                                    .arg(lbl.name);
            entries.push_back(MapLabelEntry{key, lbl.kind, lbl.sizeClass, sx, sy, text});
        }
    }
    m_labelModel.syncLabels(std::move(entries));
}

void MapController::recomputeTiles() {
    QVariantList tilesVariant;
    QVector<MapTileEntry> entries;

    // Nearest integer tile zoom keeps scaling in [0.707, 1.414] instead of stretching 2x!
    const int maxTileZ = int(std::ceil(kMaxZoom));
    const int tileZ = std::clamp(int(std::floor(m_zoom + 0.5)), 1, std::max(1, maxTileZ));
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

    const int approxCount = std::max(0, (maxTy - minTy + 1) * (maxTx - minTx + 1));
    entries.reserve(approxCount);
    tilesVariant.reserve(approxCount);

    for (int ty = minTy; ty <= maxTy; ++ty) {
        const double sy = ty * drawTileSize - originPxY;
        for (int tx = minTx; tx <= maxTx; ++tx) {
            int wrappedX = tx % numTiles;
            if (wrappedX < 0)
                wrappedX += numTiles;
            const double sx = tx * drawTileSize - originPxX;
            const QString key = QStringLiteral("%1/%2/%3/%4").arg(tileZ).arg(tx).arg(wrappedX).arg(ty);
            entries.push_back(MapTileEntry{tileZ, tx, wrappedX, ty, sx, sy, drawTileSize, key});
            tilesVariant.push_back(QVariantMap{
                {QStringLiteral("z"), tileZ},
                {QStringLiteral("x"), wrappedX},
                {QStringLiteral("y"), ty},
                {QStringLiteral("screenX"), sx},
                {QStringLiteral("screenY"), sy},
                {QStringLiteral("tileSize"), drawTileSize},
                {QStringLiteral("tileKey"), key},
            });
        }
    }

    if (!m_activeTiles.isEmpty() && m_activeTiles.first().z != tileZ && m_retainedTiles.isEmpty()) {
        m_retainedTiles = m_activeTiles;
        m_retainedTileCenterX = m_activeTileCenterX;
    }
    // Reversing back to the retained level reuses those delegates as active tiles.
    if (!m_retainedTiles.isEmpty() && m_retainedTiles.first().z == tileZ)
        m_retainedTiles.clear();
    m_activeTiles = entries;
    m_activeTileCenterX = lonToWorldX(m_centerLon);
    // Shift the entire outgoing layer together across the date line. Wrapping
    // each tile separately would collapse the partial copies at viewport edges.
    const int retainedCopy = int(std::round(m_activeTileCenterX - m_retainedTileCenterX));
    for (MapTileEntry &tile : m_retainedTiles) {
        const double size = kTileSizePx * std::pow(2.0, m_zoom - tile.z);
        const int count = 1 << tile.z;
        tile.screenX = (tile.tx + retainedCopy * count) * size - originPxX;
        tile.screenY = tile.y * size - originPxY;
        tile.tileSize = size;
        tile.retained = true;
        entries.push_back(tile);
    }
    m_visibleTiles = std::move(tilesVariant);
    m_tileModel.syncTiles(std::move(entries));
}

double MapController::minimumZoom() const {
    return std::min(kMaxZoom,
                    std::max(kMinZoom, std::log2(std::max(m_viewportWidth, m_viewportHeight) / kTileSizePx)));
}

void MapController::finishTileTransition(int tileZoom) {
    if (m_retainedTiles.isEmpty() || m_activeTiles.isEmpty() || m_activeTiles.first().z != tileZoom)
        return;
    m_retainedTiles.clear();
    m_tileModel.syncTiles(m_activeTiles);
}

void MapController::recomputeScaleBar() {
    const double worldPx = kTileSizePx * std::pow(2.0, m_zoom);
    const double cosLat = std::max(0.15, std::cos(m_centerLat * kPi / 180.0));
    const double metersPerPx = (40075016.686 * cosLat) / std::max(1.0, worldPx);
    const double targetMeters = metersPerPx * 92.0;

    static constexpr double kSteps[] = {
        50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000, 50000,
        100000, 200000, 500000, 1000000, 2000000, 5000000,
    };
    double best = kSteps[std::size(kSteps) - 1];
    for (double s : kSteps) {
        if (s >= targetMeters * 0.65) {
            best = s;
            break;
        }
    }
    m_scaleBarPixels = std::clamp(std::round(best / metersPerPx), 40.0, 132.0);
    if (best >= 1000.0) {
        m_scaleBarText = QStringLiteral("%1 km").arg(QLocale().toString(qint64(best / 1000.0)));
    } else {
        m_scaleBarText = QStringLiteral("%1 m").arg(qint64(best));
    }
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
    // World-anchored grid cells so panning NEVER splits/re-merges clusters!
    const int gridCells = std::max(1, int(std::round(worldPx / kClusterCellPx)));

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
        int cover = -1;
    };
    // Of equals the newest, which comes first in m_points.
    const auto betterCover = [this](int a, int b) {
        const int x = m_points.at(a).asset.coverScore, y = m_points.at(b).asset.coverScore;
        return x != y ? x > y : a < b;
    };

    QHash<CellKey, int> cellToBucket;
    QVector<Bucket> buckets;
    buckets.reserve(96);

    for (int i = 0; i < m_points.size(); ++i) {
        const IndexedPoint &p = m_points.at(i);
        double dxWorld = p.worldX - centerWX;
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

        int gx = int(std::floor(p.worldX * double(gridCells))) % gridCells;
        if (gx < 0)
            gx += gridCells;
        const int gy = int(std::floor(p.worldY * double(gridCells)));
        const CellKey ck{gx, gy};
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
        if (b.cover < 0 || betterCover(i, b.cover))
            b.cover = i;
    }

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
            if (betterCover(cand.cover, dst.cover))
                dst.cover = cand.cover;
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
        c.cover = b.cover;

        const GeoAsset &cover = m_points.at(c.cover).asset;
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
            {QStringLiteral("focusX"), focusPoint(cover.look.focusX)},
            {QStringLiteral("focusY"), focusPoint(cover.look.focusY)},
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
        emit mapThumbnailsNeeded(coverKeys, false);
}

QString MapController::formatDateSpan(const QVector<int> &indices) const {
    QDate dMin, dMax;
    for (int idx : indices) {
        const QDate day = captureDay(m_points.at(idx).asset);
        if (!day.isValid())
            continue;
        if (!dMin.isValid() || day < dMin)
            dMin = day;
        if (!dMax.isValid() || day > dMax)
            dMax = day;
    }
    if (!dMin.isValid())
        return QString();
    const QLocale loc;
    return Translator::formatYearMonthRange(loc, dMin, dMax, false);
}

QVariantMap MapController::pointToDrawerVariant(int pointIndex) const {
    const GeoAsset &a = m_points.at(pointIndex).asset;
    QString dateText;
    const QDate day = captureDay(a);
    if (day.isValid())
        dateText = QLocale().toString(day, QLocale::ShortFormat);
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

void MapController::openDrawerWithIndices(const QVector<int> &indices, const QString &title,
                                          const QString &subtitle) {
    QVector<int> sorted = indices;
    std::sort(sorted.begin(), sorted.end());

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
    m_drawerSubtitle = subtitle;
    m_drawerOpen = !m_drawerKeys.isEmpty();
    emit drawerChanged();
    if (!m_drawerKeys.isEmpty())
        emit mapThumbnailsNeeded(m_drawerKeys.mid(0, std::min(int(m_drawerKeys.size()), 40)), true);
}

void MapController::activateCluster(int clusterIndex) {
    if (clusterIndex < 0 || clusterIndex >= m_clusters.size())
        return;

    const Cluster cluster = m_clusters.at(clusterIndex);
    if (cluster.pointIndices.isEmpty())
        return;

    // Single photo pin: open directly in the full-screen viewer!
    if (cluster.pointIndices.size() == 1) {
        const QString clickedKey = m_points.at(cluster.cover).asset.compositeKey();
        QStringList navKeys;
        navKeys.reserve(m_clusters.size());
        int startIdx = 0;
        for (const Cluster &c : m_clusters) {
            if (c.pointIndices.size() == 1) {
                const QString k = m_points.at(c.cover).asset.compositeKey();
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

    m_selectedClusterCoverKey = m_points.at(cluster.cover).asset.compositeKey();
    const double latSpan = cluster.maxLat - cluster.minLat;
    const double lonSpan = cluster.maxLon - cluster.minLon;
    const bool canExpand = (latSpan > 0.0005 || lonSpan > 0.0005)
        && m_zoom < kMaxZoom - 0.5;

    const QString countText = tr("%Ln photos", "", int(cluster.pointIndices.size()));
    const QString dateSpan = formatDateSpan(cluster.pointIndices);
    QString place;
    if (Basemap *bm = basemap())
        place = bm->nearestPlaceName(cluster.lat, cluster.lon);

    const QString title = !place.isEmpty() ? place : countText;
    QString subtitle;
    if (!place.isEmpty()) {
        subtitle = !dateSpan.isEmpty()
            ? QStringLiteral("%1 · %2").arg(countText, dateSpan)
            : countText;
    } else {
        subtitle = dateSpan;
    }

    openDrawerWithIndices(cluster.pointIndices, title, subtitle);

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
    const QString title = tr("%Ln photos in view", "", int(allVisible.size()));
    const QString dateSpan = formatDateSpan(allVisible);
    openDrawerWithIndices(allVisible, title, dateSpan);
}

void MapController::closeDrawer() {
    if (!m_drawerOpen && m_drawerKeys.isEmpty())
        return;
    m_drawerOpen = false;
    m_drawerTitle.clear();
    m_drawerSubtitle.clear();
    m_drawerKeys.clear();
    m_drawerPhotos.clear();
    m_selectedClusterCoverKey.clear();
    emit drawerChanged();
    recomputeClusters();
}

void MapController::pruneDrawerAsset(const QString &compositeKey) {
    if (compositeKey.isEmpty())
        return;
    if (m_selectedClusterCoverKey == compositeKey)
        m_selectedClusterCoverKey.clear();
    if (m_drawerKeys.isEmpty())
        return;
    bool removed = false;
    for (int i = m_drawerKeys.size() - 1; i >= 0; --i) {
        if (m_drawerKeys.at(i) == compositeKey) {
            m_drawerKeys.removeAt(i);
            if (i < m_drawerPhotos.size())
                m_drawerPhotos.removeAt(i);
            removed = true;
        }
    }
    if (!removed)
        return;
    if (m_drawerKeys.isEmpty()) {
        closeDrawer();
    } else {
        emit drawerChanged();
    }
}

void MapController::openDrawerPhoto(int index) {
    if (index < 0 || index >= m_drawerKeys.size())
        return;
    emit openViewerRequested(m_drawerKeys, index);
}

QVariantList MapController::searchPlaces(const QString &query) const {
    constexpr int kResults = 8;
    constexpr double kSameTownKm = 15.0;
    Basemap *bm = basemap();
    if (!bm)
        return {};
    Regions *regions = m_regions && m_regions->isLoaded() ? m_regions.get() : nullptr;

    struct Town {
        QString name;
        int state = -1;
        double lat = 0.0, lon = 0.0;
    };
    QVector<Town> towns;
    QVariantList results;
    const QVariantList hits = bm->searchPlaces(query, 2 * kResults); // spares for the repeated ones
    for (const QVariant &hit : hits) {
        QVariantMap place = hit.toMap();
        const QString name = place.value(QStringLiteral("name")).toString();
        const QString kind = place.value(QStringLiteral("kind")).toString();
        const double lat = place.value(QStringLiteral("lat")).toDouble();
        const double lon = place.value(QStringLiteral("lon")).toDouble();
        const bool city = kind == QLatin1String("city");

        QString detail;
        int state = -1;
        if (regions && kind != QLatin1String("country")) {
            const Regions::Location at = regions->at(lat, lon);
            state = at.state;
            detail = regions->region(at.country).name;
            const QString stateName = regions->region(at.state).name;
            if (city && !stateName.isEmpty() && stateName != detail) // not "Monaco, Monaco"
                detail = stateName + QStringLiteral(", ") + detail;
        }
        if (city) {
            // Not while the state is unknown: Kansas City is two cities, in two states.
            const bool repeated = state >= 0 && std::any_of(towns.cbegin(), towns.cend(), [&](const Town &town) {
                return town.state == state && town.name == name
                    && haversineKm(town.lat, town.lon, lat, lon) < kSameTownKm;
            });
            if (repeated)
                continue;
            towns.push_back({name, state, lat, lon});
        }
        place.insert(QStringLiteral("detail"), detail);
        results.push_back(place);
        if (results.size() == kResults)
            break;
    }
    return results;
}

void MapController::preparePlaceSearch() {
    if (m_regions)
        return;
    m_regions = std::make_shared<Regions>();
    if (!m_ioPool) {
        m_regions->ensureLoaded();
        emit placeDetailsReady();
        return;
    }
    QPointer<MapController> self(this);
    m_ioPool->start([self, regions = m_regions] {
        if (!self || !regions->ensureLoaded())
            return;
        QMetaObject::invokeMethod(self.data(), &MapController::placeDetailsReady, Qt::QueuedConnection);
    });
}

void MapController::jumpToPlace(double lat, double lon, double zoom) {
    setCenterAndZoom(lat, lon, zoom);
}

} // namespace chitra
