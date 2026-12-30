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
#include <QPointF>
#include <QPointer>
#include <QSet>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <memory>
#include <tuple>

namespace chitra {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMaxMercatorLat = 85.05112878;
constexpr int kMaxDrawerPhotos = 160;
constexpr double kFixedWorld = 4294967296.0; // 2^32: the world's width in m_worldX and m_worldY
constexpr quint32 kFixedMax = 0xffffffffu;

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
// MapPinModel

MapPinModel::MapPinModel(QObject *parent)
    : QAbstractListModel(parent) {}

int MapPinModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : int(m_pins.size());
}

QVariant MapPinModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_pins.size())
        return QVariant();
    const MapPinEntry &p = m_pins.at(index.row());
    switch (role) {
    case KeyRole: return p.key;
    case ClusterIndexRole: return p.clusterIndex;
    case ScreenXRole: return p.screenX;
    case ScreenYRole: return p.screenY;
    case CountRole: return p.count;
    case CoverThumbUrlRole: return p.coverThumbUrl;
    case CoverFilenameRole: return p.coverFilename;
    case FocusXRole: return p.focusX;
    case FocusYRole: return p.focusY;
    case IsVideoRole: return p.isVideo;
    case SelectedRole: return p.selected;
    default: return QVariant();
    }
}

QHash<int, QByteArray> MapPinModel::roleNames() const {
    return {
        {KeyRole, "pinKey"},
        {ClusterIndexRole, "clusterIndex"},
        {ScreenXRole, "screenX"},
        {ScreenYRole, "screenY"},
        {CountRole, "pinCount"},
        {CoverThumbUrlRole, "coverThumbUrl"},
        {CoverFilenameRole, "coverFilename"},
        {FocusXRole, "focusX"},
        {FocusYRole, "focusY"},
        {IsVideoRole, "isVideo"},
        {SelectedRole, "selected"},
    };
}

void MapPinModel::syncPins(QVector<MapPinEntry> nextPins) {
    if (nextPins.isEmpty()) {
        clear();
        return;
    }

    QHash<QString, int> nextIndex;
    nextIndex.reserve(nextPins.size());
    for (int i = 0; i < nextPins.size(); ++i)
        nextIndex.insert(nextPins.at(i).key, i);

    for (int i = int(m_pins.size()) - 1; i >= 0; --i) {
        if (!nextIndex.contains(m_pins.at(i).key)) {
            beginRemoveRows(QModelIndex(), i, i);
            m_pins.removeAt(i);
            endRemoveRows();
        }
    }

    QSet<QString> present;
    present.reserve(m_pins.size());
    int firstChanged = -1;
    int lastChanged = -1;
    for (int i = 0; i < m_pins.size(); ++i) {
        MapPinEntry &dst = m_pins[i];
        const MapPinEntry &src = nextPins.at(nextIndex.value(dst.key));
        present.insert(dst.key);
        if (std::abs(dst.screenX - src.screenX) > 0.05
            || std::abs(dst.screenY - src.screenY) > 0.05
            || dst.clusterIndex != src.clusterIndex
            || dst.count != src.count
            || dst.coverThumbUrl != src.coverThumbUrl
            || dst.coverFilename != src.coverFilename
            || dst.focusX != src.focusX
            || dst.focusY != src.focusY
            || dst.isVideo != src.isVideo
            || dst.selected != src.selected) {
            dst = src;
            if (firstChanged < 0)
                firstChanged = i;
            lastChanged = i;
        }
    }
    if (firstChanged >= 0) {
        emit dataChanged(index(firstChanged), index(lastChanged),
                         {ClusterIndexRole, ScreenXRole, ScreenYRole, CountRole, CoverThumbUrlRole,
                          CoverFilenameRole, FocusXRole, FocusYRole, IsVideoRole, SelectedRole});
    }

    QVector<MapPinEntry> toAdd;
    for (const MapPinEntry &e : nextPins) {
        if (!present.contains(e.key))
            toAdd.push_back(e);
    }
    if (!toAdd.isEmpty()) {
        const int start = int(m_pins.size());
        beginInsertRows(QModelIndex(), start, start + int(toAdd.size()) - 1);
        for (MapPinEntry &e : toAdd)
            m_pins.push_back(std::move(e));
        endInsertRows();
    }
}

void MapPinModel::clear() {
    if (m_pins.isEmpty())
        return;
    beginRemoveRows(QModelIndex(), 0, int(m_pins.size()) - 1);
    m_pins.clear();
    endRemoveRows();
}

// ---------------------------------------------------------------------------
// MapController

struct MapController::Projection {
    double worldPx = 0.0;
    double centerWX = 0.0;
    double centerWY = 0.0;
    double width = 0.0;
    double height = 0.0;

    // The copy of the world nearest to the center.
    QPointF toScreen(const QPointF &world) const {
        double dx = world.x() - centerWX;
        if (dx > 0.5)
            dx -= 1.0;
        else if (dx < -0.5)
            dx += 1.0;
        return {width * 0.5 + dx * worldPx, height * 0.5 + (world.y() - centerWY) * worldPx};
    }
    bool shows(const QPointF &screen, double pad = 0.0) const {
        return screen.x() >= -pad && screen.x() <= width + pad && screen.y() >= -pad && screen.y() <= height + pad;
    }
};

// Shows the photos Projection does, but without a branch or a double for each of them: a pan asks
// this of the whole library.
struct MapController::ViewWindow {
    quint32 left = 0;
    quint32 top = 0;
    quint32 spanX = kFixedMax;
    quint32 spanY = 0;
    bool onWorld = false; // false when the view is all above or below the world

    explicit ViewWindow(const Projection &proj) {
        // Rounded down as the photos are, so one right on the edge stays in view.
        const auto fixed = [](double world) { return qint64(std::floor(world * kFixedWorld)); };
        const double halfW = proj.width * 0.5 / proj.worldPx;
        const double halfH = proj.height * 0.5 / proj.worldPx;
        if (proj.width < proj.worldPx) {
            const qint64 from = fixed(proj.centerWX - halfW);
            left = quint32(from); // wraps
            spanX = quint32(std::min(fixed(proj.centerWX + halfW) - from, qint64(kFixedMax)));
        }
        const qint64 from = fixed(proj.centerWY - halfH);
        const qint64 to = fixed(proj.centerWY + halfH);
        onWorld = to >= 0 && from <= qint64(kFixedMax);
        if (onWorld) {
            top = quint32(std::max(from, qint64(0)));
            spanY = quint32(std::min(to, qint64(kFixedMax))) - top;
        }
    }
    bool shows(quint32 x, quint32 y) const {
        return int(x - left <= spanX) & int(y - top <= spanY) & int(onWorld);
    }
};

MapController::CellRegion MapController::CellRegion::between(int grid, int left, int right, int top, int bottom) {
    CellRegion region;
    region.grid = grid;
    region.w = std::min(right - left + 1, grid);
    region.x0 = region.w == grid ? 0 : (left % grid + grid) % grid;
    region.y0 = std::clamp(top, 0, grid - 1);
    region.h = std::clamp(bottom, 0, grid - 1) - region.y0 + 1;
    return region;
}

bool MapController::CellRegion::holds(const CellRegion &other) const {
    if (grid != other.grid || other.y0 < y0 || other.y0 + other.h > y0 + h)
        return false;
    return w == grid || (other.x0 - x0 + grid) % grid + other.w <= w;
}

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
    m_sized = true;
    if (sizeChanged && m_openedOn)
        openOn(m_openedOn);
    else if (sizeChanged)
        recomputeViewport();
    if (!m_loading)
        m_openedOn.reset();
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
    autoFit = autoFit || m_fitPending; // the load this one replaces was to fit the map
    m_fitPending = autoFit && !m_hasFittedOnce && m_ioPool;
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
                // A load this one replaced may have set it. The photos are the same, but a sync has
                // ended or the map was opened again: thumbnails that failed to come are asked for again.
                onGui([self] {
                    self->setLoading(false);
                    self->requestThumbnailsAgain();
                });
                return;
            }
            onGui([self] { self->setLoading(true); });
            if (autoFit) {
                onGui([self, bounds = db.geoBounds(read)] {
                    if (self->m_fitPending)
                        self->openOn(bounds);
                });
            }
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

void MapController::openOn(const std::optional<GeoBounds> &bounds) {
    m_fitPending = false;
    m_openedOn = bounds;
    if (!bounds) {
        setCenterAndZoom(20.0, 0.0, 2.5); // the world, not where the last visit ended
        return;
    }
    m_hasFittedOnce = true;
    fitView(*bounds);
}

// The map was told what to show, so fitting it to all photos would undo that.
void MapController::wasSentElsewhere() {
    m_openedOn.reset();
    if (std::exchange(m_fitPending, false))
        m_hasFittedOnce = true;
}

void MapController::applyLoadedAssets(QVector<GeoAsset> assets, bool autoFit) {
    m_loading = false;
    m_fitPending = false;
    if (m_sized)
        m_openedOn.reset();
    ++m_loads;
    m_pointsRevision = 0;
    m_requestedCovers.clear();
    releaseCells();
    m_points.clear();
    m_points.reserve(assets.size());
    m_worldX.clear();
    m_worldX.reserve(assets.size());
    m_worldY.clear();
    m_worldY.reserve(assets.size());
    for (GeoAsset &a : assets) {
        if (!std::isfinite(a.latitude) || !std::isfinite(a.longitude))
            continue;
        m_worldX.push_back(quint32(quint64(lonToWorldX(a.longitude) * kFixedWorld))); // 180° wraps to 0
        m_worldY.push_back(quint32(std::clamp(latToWorldY(a.latitude) * kFixedWorld, 0.0, double(kFixedMax))));
        m_points.push_back(std::move(a));
    }
    if (m_regions)
        findPhotoPlaces();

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
    m_fitPending = false;
    m_openedOn.reset();
    m_sized = false;
    m_regions.reset();
    m_photoPlaces.reset();
    if (m_tileProvider)
        m_tileProvider->clearMemoryCache();
    const bool hadTiles = !m_activeTiles.isEmpty();
    m_tileModel.clear();
    m_activeTiles.clear();
    m_retainedTiles.clear();
    m_labelModel.clear();
    if (m_points.isEmpty() && m_clusters.isEmpty() && !m_drawerOpen && !m_loading && !hadTiles)
        return;
    m_loading = false;
    m_pointsRevision = 0;
    m_points.clear();
    m_points.squeeze();
    m_worldX.clear();
    m_worldX.squeeze();
    m_worldY.clear();
    m_worldY.squeeze();
    releaseCells();
    m_clusters.clear();
    m_pinModel.clear();
    m_requestedCovers.clear();
    m_visiblePhotoCount = 0;
    m_hasFittedOnce = false;
    closeDrawer();
    emit dataChanged();
    emit clustersChanged();
    emit viewportChanged();
}

void MapController::panByPixels(double dx, double dy) {
    if (m_fitPending)
        return; // nothing is shown yet that could be moved
    const double worldPx = kTileSizePx * std::pow(2.0, m_zoom);
    if (worldPx <= 0.0)
        return;
    const double cx = lonToWorldX(m_centerLon) - dx / worldPx;
    const double cy = latToWorldY(m_centerLat) - dy / worldPx;
    m_centerLon = worldXToLon(cx);
    m_centerLat = worldYToLat(cy);
    m_openedOn.reset();
    recomputeViewport();
}

void MapController::zoomAt(double deltaZoom, double anchorX, double anchorY) {
    if (m_fitPending)
        return; // as in panByPixels()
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
    m_openedOn.reset();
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
    wasSentElsewhere();
    recomputeViewport();
}

void MapController::fitAllPhotos() {
    if (m_fitPending || (m_openedOn && m_points.isEmpty()))
        return; // under way, or done
    if (m_points.isEmpty()) {
        setCenterAndZoom(20.0, 0.0, 2.5);
        m_hasFittedOnce = false; // photos still being read are fitted when they are here
        return;
    }
    double minLat = 90.0, maxLat = -90.0;
    double minLon = 180.0, maxLon = -180.0;
    for (const GeoAsset &a : m_points) {
        minLat = std::min(minLat, a.latitude);
        maxLat = std::max(maxLat, a.latitude);
        minLon = std::min(minLon, a.longitude);
        maxLon = std::max(maxLon, a.longitude);
    }
    fitBounds(minLat, maxLat, minLon, maxLon);
}

void MapController::fitBounds(double minLat, double maxLat, double minLon, double maxLon) {
    wasSentElsewhere();
    fitView({minLat, maxLat, minLon, maxLon});
}

void MapController::fitView(GeoBounds bounds) {
    // Keep pins comfortably inside the visible map area (above any open overlay drawer)
    // and clear of the floating zoom controls.
    const double usableH = std::max(140.0, m_viewportHeight - m_bottomInset);
    const double padW = std::max(120.0, m_viewportWidth - 200.0);
    const double padH = std::max(120.0, usableH - 160.0);

    const double x0 = lonToWorldX(bounds.minLon);
    const double x1 = lonToWorldX(bounds.maxLon);
    const double y0 = latToWorldY(bounds.maxLat); // smaller y = further north
    const double y1 = latToWorldY(bounds.minLat);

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
    if (m_fitPending)
        return;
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
    if (m_tileProvider) {
        m_tileProvider->setViewFocus(tileZ, centerPxX / drawTileSize, centerPxY / drawTileSize,
                                     m_viewportWidth * 0.5 / drawTileSize, m_viewportHeight * 0.5 / drawTileSize);
    }

    const int approxCount = std::max(0, (maxTy - minTy + 1) * (maxTx - minTx + 1));
    entries.reserve(approxCount);

    for (int ty = minTy; ty <= maxTy; ++ty) {
        const double sy = ty * drawTileSize - originPxY;
        for (int tx = minTx; tx <= maxTx; ++tx) {
            int wrappedX = tx % numTiles;
            if (wrappedX < 0)
                wrappedX += numTiles;
            const double sx = tx * drawTileSize - originPxX;
            const QString key = QStringLiteral("%1/%2/%3/%4").arg(tileZ).arg(tx).arg(wrappedX).arg(ty);
            entries.push_back(MapTileEntry{tileZ, tx, wrappedX, ty, sx, sy, drawTileSize, key});
        }
    }

    const auto inViewport = [&](const MapTileEntry &tile) {
        return tile.screenX < m_viewportWidth && tile.screenX + tile.tileSize > 0.0
            && tile.screenY < m_viewportHeight && tile.screenY + tile.tileSize > 0.0;
    };

    const double newCenterX = lonToWorldX(m_centerLon);
    if (!m_activeTiles.isEmpty() && m_activeTiles.first().z != tileZ && m_retainedTiles.isEmpty()) {
        // Capture only outgoing tiles intersecting the previous or new viewport so off-screen
        // pan-ring delegates don't hold GPU textures, while keeping the captured fallback
        // delegates alive through rapid zoom reversals (e.g. 4 -> 5 -> 4.6) until the
        // replacement zoom level finishes.
        const int retainedCopy = int(std::round(newCenterX - m_activeTileCenterX));
        const int oldZ = m_activeTiles.first().z;
        const double newSize = kTileSizePx * std::pow(2.0, m_zoom - oldZ);
        const int oldCount = 1 << oldZ;
        m_retainedTiles.reserve(m_activeTiles.size());
        for (const MapTileEntry &tile : m_activeTiles) {
            const bool wasVisible = inViewport(tile);
            const double newX = (tile.tx + retainedCopy * oldCount) * newSize - originPxX;
            const double newY = tile.y * newSize - originPxY;
            const bool nowVisible = newX < m_viewportWidth && newX + newSize > 0.0
                && newY < m_viewportHeight && newY + newSize > 0.0;
            if (wasVisible || nowVisible)
                m_retainedTiles.push_back(tile);
        }
        m_retainedTileCenterX = m_activeTileCenterX;
    }
    // Reversing back to the retained level reuses those delegates as active tiles.
    if (!m_retainedTiles.isEmpty() && m_retainedTiles.first().z == tileZ)
        m_retainedTiles.clear();
    m_activeTiles = entries;
    m_activeTileCenterX = newCenterX;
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
    m_scaleBarMeters = best;
}

QString MapController::scaleBarText() const {
    return m_scaleBarMeters >= 1000.0 ? QStringLiteral("%1 km").arg(QLocale().toString(qint64(m_scaleBarMeters / 1000.0)))
                                      : QStringLiteral("%1 m").arg(qint64(m_scaleBarMeters));
}

// The address changes with every load of the photos. A pin outlives a load, and would go on
// showing an edited photo's old thumbnail if its picture's address stayed as it was.
QString MapController::thumbUrlForAsset(const GeoAsset &asset) const {
    // In one call: the key's own "%2B" must not be taken for the second place.
    return QStringLiteral("image://chitra/thumb/%1?c=%2")
        .arg(QString::fromUtf8(QUrl::toPercentEncoding(asset.compositeKey())), QString::number(m_loads));
}

MapController::Projection MapController::projection() const {
    return {kTileSizePx * std::pow(2.0, m_zoom), lonToWorldX(m_centerLon), latToWorldY(m_centerLat),
            m_viewportWidth, m_viewportHeight};
}

void MapController::buildCells(const CellRegion &region) {
    m_cells.clear();
    m_pointCell.resize(m_points.size());
    QVector<int> cellAt(qsizetype(region.w) * region.h, -1); // each square's index in m_cells
    const quint64 grid = quint64(region.grid);
    const quint32 *worldX = m_worldX.constData();
    const quint32 *worldY = m_worldY.constData();
    int *pointCell = m_pointCell.data();
    for (int i = 0, n = int(m_points.size()); i < n; ++i) {
        // Most photos are elsewhere: they are left here, before their (large) GeoAsset is read.
        pointCell[i] = -1;
        const int ry = int((worldY[i] * grid) >> 32) - region.y0;
        if (ry < 0 || ry >= region.h)
            continue;
        int rx = int((worldX[i] * grid) >> 32) - region.x0;
        if (rx < 0)
            rx += region.grid;
        if (rx >= region.w)
            continue;
        int &index = cellAt[qsizetype(ry) * region.w + rx];
        if (index < 0) {
            index = int(m_cells.size());
            m_cells.push_back(Cell{});
        }
        pointCell[i] = index;
        Cell &cell = m_cells[index];
        if (cell.cover < 0 || betterCover(i, cell.cover))
            cell.cover = i;
        const GeoAsset &a = m_points.at(i);
        cell.sumWX += worldX[i] / kFixedWorld;
        cell.sumWY += worldY[i] / kFixedWorld;
        cell.sumLat += a.latitude;
        cell.sumLon += a.longitude;
        cell.minLat = std::min(cell.minLat, a.latitude);
        cell.maxLat = std::max(cell.maxLat, a.latitude);
        cell.minLon = std::min(cell.minLon, a.longitude);
        cell.maxLon = std::max(cell.maxLon, a.longitude);
        ++cell.count;
    }
    m_cellRegion = region;
}

void MapController::releaseCells() {
    m_cellRegion = {};
    m_cells.clear();
    m_cells.squeeze();
    m_pointCell.clear();
    m_pointCell.squeeze();
}

QVector<int> MapController::pointsOf(const Cluster &cluster) const {
    QVector<bool> wanted(m_cells.size(), false);
    for (int cell : cluster.cells)
        wanted[cell] = true;
    QVector<int> points;
    points.reserve(cluster.count);
    for (int i = 0; i < m_pointCell.size(); ++i) {
        const int cell = m_pointCell.at(i);
        if (cell >= 0 && wanted.at(cell))
            points.push_back(i);
    }
    return points;
}

void MapController::recomputeClusters() {
    m_clusters.clear();
    m_visiblePhotoCount = 0;

    if (m_points.isEmpty() || m_viewportWidth <= 0.0 || m_viewportHeight <= 0.0) {
        m_pinModel.clear();
        emit clustersChanged();
        return;
    }

    const Projection proj = projection();
    const ViewWindow view(proj);
    const quint32 *worldX = m_worldX.constData();
    const quint32 *worldY = m_worldY.constData();
    int inView = 0;
    for (qsizetype i = 0, n = m_worldX.size(); i < n; ++i)
        inView += int(view.shows(worldX[i], worldY[i]));
    m_visiblePhotoCount = inView;

    // World-anchored grid cells so panning NEVER splits/re-merges clusters!
    const int gridCells = std::max(1, int(std::round(proj.worldPx / kClusterCellPx)));
    // One more square than the view touches on every side, for the margin below.
    const auto cellAt = [&](double world) { return int(std::floor(world * double(gridCells))); };
    const double halfW = proj.width * 0.5 / proj.worldPx;
    const double halfH = proj.height * 0.5 / proj.worldPx;
    const int left = cellAt(proj.centerWX - halfW) - 1;
    const int right = cellAt(proj.centerWX + halfW) + 1;
    const int top = cellAt(proj.centerWY - halfH) - 1;
    const int bottom = cellAt(proj.centerWY + halfH) + 1;
    if (!m_cellRegion.holds(CellRegion::between(gridCells, left, right, top, bottom))) {
        const int slackX = std::max(8, (right - left + 1) / 2);
        const int slackY = std::max(8, (bottom - top + 1) / 2);
        buildCells(CellRegion::between(gridCells, left - slackX, right + slackX, top - slackY, bottom + slackY));
    }

    struct Bucket {
        double sumSX = 0.0;
        double sumSY = 0.0;
        double sumLat = 0.0;
        double sumLon = 0.0;
        double minLat = 90.0;
        double maxLat = -90.0;
        double minLon = 180.0;
        double maxLon = -180.0;
        int count = 0;
        int cover = -1;
        QVector<int> cells;
    };

    // A cell is on the map or not as a whole, by where its photos are on average. None of them is
    // farther from there than the cell is wide, so the margin keeps every cell with a photo in view.
    const double cellPx = proj.worldPx / double(gridCells);
    QVector<Bucket> buckets;
    buckets.reserve(96);
    for (int i = 0; i < m_cells.size(); ++i) {
        const Cell &cell = m_cells.at(i);
        const double n = double(cell.count);
        const QPointF at = proj.toScreen({cell.sumWX / n, cell.sumWY / n});
        if (!proj.shows(at, cellPx))
            continue;
        buckets.push_back(Bucket{at.x() * n, at.y() * n, cell.sumLat, cell.sumLon, cell.minLat, cell.maxLat,
                                 cell.minLon, cell.maxLon, cell.count, cell.cover, {i}});
    }

    std::sort(buckets.begin(), buckets.end(), [](const Bucket &a, const Bucket &b) {
        return a.count != b.count ? a.count > b.count : a.cover < b.cover;
    });

    const double sepSq = kMinPinSeparationPx * kMinPinSeparationPx;
    QVector<Bucket> merged;
    merged.reserve(buckets.size());

    for (Bucket &cand : buckets) {
        const double cx = cand.sumSX / double(cand.count);
        const double cy = cand.sumSY / double(cand.count);

        int targetIdx = -1;
        for (int j = 0; j < merged.size(); ++j) {
            const Bucket &m = merged.at(j);
            const double mx = m.sumSX / double(m.count);
            const double my = m.sumSY / double(m.count);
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
            dst.count += cand.count;
            if (betterCover(cand.cover, dst.cover))
                dst.cover = cand.cover;
            dst.cells.append(cand.cells);
        }
    }

    m_clusters.reserve(merged.size());
    QVector<MapPinEntry> pins;
    pins.reserve(merged.size());
    QStringList coverKeys;
    coverKeys.reserve(merged.size());

    for (int i = 0; i < merged.size(); ++i) {
        Bucket &b = merged[i];
        const double cnt = double(b.count);
        Cluster c;
        c.screenX = b.sumSX / cnt;
        c.screenY = b.sumSY / cnt;
        c.lat = b.sumLat / cnt;
        c.lon = b.sumLon / cnt;
        c.minLat = b.minLat;
        c.maxLat = b.maxLat;
        c.minLon = b.minLon;
        c.maxLon = b.maxLon;
        c.count = b.count;
        c.cover = b.cover;
        c.cells = std::move(b.cells);

        const GeoAsset &cover = m_points.at(c.cover);
        const QString coverKey = cover.compositeKey();
        coverKeys.push_back(coverKey);

        MapPinEntry pin;
        pin.key = coverKey;
        pin.clusterIndex = i;
        pin.screenX = c.screenX;
        pin.screenY = c.screenY;
        pin.count = c.count;
        pin.coverThumbUrl = thumbUrlForAsset(cover);
        pin.coverFilename = cover.filename;
        pin.focusX = focusPoint(cover.look.focusX);
        pin.focusY = focusPoint(cover.look.focusY);
        pin.isVideo = cover.isVideo();
        pin.selected = m_drawerOpen && !m_selectedClusterCoverKey.isEmpty() && coverKey == m_selectedClusterCoverKey;
        pins.push_back(std::move(pin));
        m_clusters.push_back(std::move(c));
    }

    m_pinModel.syncPins(std::move(pins));
    emit clustersChanged();

    // The whole list, not only the new ones: a later lookup replaces one still running.
    QStringList covers = coverKeys;
    covers.sort();
    if (!covers.isEmpty() && covers != m_requestedCovers) {
        m_requestedCovers = std::move(covers);
        emit mapThumbnailsNeeded(coverKeys, false);
    }
}

QString MapController::formatDateSpan(const QVector<int> &indices) const {
    QDate dMin, dMax;
    for (int idx : indices) {
        const QDate day = captureDay(m_points.at(idx));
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
    const GeoAsset &a = m_points.at(pointIndex);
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
        {QStringLiteral("focusX"), focusPoint(a.look.focusX)},
        {QStringLiteral("focusY"), focusPoint(a.look.focusY)},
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
        m_drawerKeys.push_back(m_points.at(ptIdx).compositeKey());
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

    // Single photo pin: open directly in the full-screen viewer!
    if (cluster.count == 1) {
        const QString clickedKey = m_points.at(cluster.cover).compositeKey();
        QStringList navKeys;
        navKeys.reserve(m_clusters.size());
        int startIdx = 0;
        for (const Cluster &c : m_clusters) {
            if (c.count == 1) {
                const QString k = m_points.at(c.cover).compositeKey();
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

    m_selectedClusterCoverKey = m_points.at(cluster.cover).compositeKey();
    const double latSpan = cluster.maxLat - cluster.minLat;
    const double lonSpan = cluster.maxLon - cluster.minLon;
    const bool canExpand = (latSpan > 0.0005 || lonSpan > 0.0005)
        && m_zoom < kMaxZoom - 0.5;

    const QVector<int> points = pointsOf(cluster);
    const QString countText = tr("%Ln photos", "", cluster.count);
    const QString dateSpan = formatDateSpan(points);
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

    openDrawerWithIndices(points, title, subtitle);

    if (canExpand) {
        fitBounds(cluster.minLat, cluster.maxLat, cluster.minLon, cluster.maxLon);
    } else {
        recomputeClusters();
    }
}

void MapController::openVisiblePhotosDrawer() {
    // The same photos m_visiblePhotoCount counts, which the button that opens this says.
    const ViewWindow view(projection());
    QVector<int> allVisible;
    for (int i = 0; i < m_worldX.size(); ++i) {
        if (view.shows(m_worldX.at(i), m_worldY.at(i)))
            allVisible.push_back(i);
    }
    if (allVisible.isEmpty())
        return;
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

void MapController::requestThumbnailsAgain() {
    m_requestedCovers.clear();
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

// Where the photos are, coarsely: which squares of the map have one, and which countries and states.
struct MapController::PhotoPlaces {
    static constexpr int kSquareBits = 14; // 16,384 across the world: 2.4 km at the equator
    static constexpr double kNearKm = 5.0; // from the edge of a town
    std::vector<quint32> squares; // the row, then the column, in order
    QSet<int> regions;

    PhotoPlaces(const QVector<quint32> &worldX, const QVector<quint32> &worldY, Regions &outlines) {
        quint32 last = 0;
        for (qsizetype i = 0; i < worldX.size(); ++i) {
            const quint32 square = (worldY[i] >> (32 - kSquareBits)) << kSquareBits | worldX[i] >> (32 - kSquareBits);
            if (squares.empty() || square != last) // mostly taken where the last one was
                squares.push_back(last = square);
        }
        std::sort(squares.begin(), squares.end());
        squares.erase(std::unique(squares.begin(), squares.end()), squares.end());
        squares.shrink_to_fit();
        constexpr double across = 1 << kSquareBits;
        for (const quint32 square : squares) {
            const Regions::Location at = outlines.at(worldYToLat(((square >> kSquareBits) + 0.5) / across),
                                                     worldXToLon(((square & ((1u << kSquareBits) - 1)) + 0.5) / across));
            regions << at.country << at.state;
        }
        regions.remove(-1);
    }

    bool isNear(double lat, double lon, double km) const {
        constexpr int across = 1 << kSquareBits;
        const double radius = km * across / (2 * kPi * kEarthRadiusKm * std::max(0.05, std::cos(lat * kPi / 180.0)));
        const double x = lonToWorldX(lon) * across, y = latToWorldY(lat) * across;
        const auto hasAny = [&](int row, int from, int to) {
            const quint32 begin = quint32(row) << kSquareBits;
            const auto square = std::lower_bound(squares.cbegin(), squares.cend(), begin + quint32(std::max(from, 0)));
            return from <= to && square != squares.cend() && *square <= begin + quint32(std::min(to, across - 1));
        };
        for (int row = std::max(0, int(std::floor(y - radius))), last = std::min(across - 1, int(std::floor(y + radius))); row <= last; ++row) {
            const double off = std::max({0.0, row - y, y - (row + 1)});
            const double half = std::sqrt(std::max(0.0, radius * radius - off * off));
            const int from = int(std::floor(x - half)), to = int(std::floor(x + half));
            if (hasAny(row, from, to) || (from < 0 && hasAny(row, from + across, across - 1)) || (to >= across && hasAny(row, 0, to - across)))
                return true;
        }
        return false;
    }
};

// Those of that name, or with a typo in it, best first: as Basemap::searchPlaces() lists a place.
QVariantList MapController::groupsCalled(const QString &query, bool guess) const {
    const QByteArray key = placeKey(query).toUtf8();
    const int most = typosAllowed(key.size());
    if (!m_regions || !m_regions->isLoaded() || key.size() < 2 || (guess && most == 0))
        return {};
    struct Found {
        int score;
        bool photos;
        qsizetype members;
        QVariantMap place;
    };
    std::vector<Found> found;
    for (const int id : m_regions->groups()) {
        const Regions::Region region = m_regions->region(id);
        int score = -1;
        for (const QString &name : region.searchNames) {
            const int one = guess ? labelTypos(name.toUtf8(), key, most) : labelScore(name.toUtf8(), key);
            if (one >= 0 && (score < 0 || one < score))
                score = one;
        }
        if (score < 0)
            continue;
        const Regions::Group group = m_regions->group(id);
        const bool photos = !m_photoPlaces || std::any_of(group.members.cbegin(), group.members.cend(), [&](int member) {
            return m_photoPlaces->regions.contains(member);
        });
        found.push_back({score, photos, group.members.size(),
                         {{QStringLiteral("name"), region.name}, {QStringLiteral("kind"), QStringLiteral("region")},
                          {QStringLiteral("lat"), group.lat}, {QStringLiteral("lon"), group.lon}, {QStringLiteral("zoom"), group.zoom},
                          {QStringLiteral("score"), score}, {QStringLiteral("photos"), photos}}});
    }
    std::stable_sort(found.begin(), found.end(), [](const Found &a, const Found &b) {
        return std::make_tuple(a.score, !a.photos, b.members) < std::make_tuple(b.score, !b.photos, a.members);
    });
    QVariantList places;
    for (const Found &one : found)
        places << one.place;
    return places;
}

QVariantList MapController::searchPlaces(const QString &query) const {
    constexpr int kResults = 8, kGuesses = 5;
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
    Basemap::PhotosAt photosAt;
    if (regions && m_photoPlaces) {
        photosAt = [&](Basemap::LabelKind kind, double lat, double lon, double reachKm) {
            if (kind == Basemap::LabelCity)
                return m_photoPlaces->isNear(lat, lon, reachKm + PhotoPlaces::kNearKm);
            const Regions::Location at = regions->at(lat, lon);
            return m_photoPlaces->regions.contains(kind == Basemap::LabelCountry ? at.country : at.state);
        };
    }
    int most = kResults;
    QVariantList hits = bm->searchPlaces(query, 2 * most, photosAt); // spares for the repeated ones
    QVariantList groups = groupsCalled(query, false);
    if (hits.isEmpty() && groups.isEmpty()) {
        most = kGuesses;
        hits = bm->guessPlaces(query, 2 * most, photosAt);
        groups = groupsCalled(query, true);
    }
    // A group is larger than any place that is as good a match.
    for (auto group = groups.crbegin(); group != groups.crend(); ++group) {
        const auto rank = [](const QVariant &place) {
            const QVariantMap map = place.toMap();
            return std::make_pair(map.value(QStringLiteral("score")).toInt(), !map.value(QStringLiteral("photos")).toBool());
        };
        hits.insert(std::find_if(hits.cbegin(), hits.cend(), [&](const QVariant &hit) { return rank(hit) >= rank(*group); }), *group);
    }
    for (const QVariant &hit : hits) {
        QVariantMap place = hit.toMap();
        const QString name = place.value(QStringLiteral("name")).toString();
        const QString kind = place.value(QStringLiteral("kind")).toString();
        const double lat = place.value(QStringLiteral("lat")).toDouble();
        const double lon = place.value(QStringLiteral("lon")).toDouble();
        const bool city = kind == QLatin1String("city");

        QString detail;
        int state = -1;
        if (regions && kind != QLatin1String("country") && kind != QLatin1String("region")) {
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
        if (results.size() == most)
            break;
    }
    return results;
}

void MapController::preparePlaceSearch() {
    if (m_regions)
        return;
    m_regions = std::make_shared<Regions>();
    findPhotoPlaces();
}

void MapController::findPhotoPlaces() {
    if (!m_ioPool) {
        if (m_regions->ensureLoaded())
            m_photoPlaces = std::make_shared<const PhotoPlaces>(m_worldX, m_worldY, *m_regions);
        emit placeDetailsReady();
        return;
    }
    QPointer<MapController> self(this);
    m_ioPool->start([self, regions = m_regions, loads = m_loads, worldX = m_worldX, worldY = m_worldY] {
        if (!self || !regions->ensureLoaded())
            return;
        const auto places = std::make_shared<const PhotoPlaces>(worldX, worldY, *regions);
        QMetaObject::invokeMethod(self.data(), [self, regions, loads, places] {
            if (!self || self->m_regions != regions || self->m_loads != loads)
                return; // Places was left, or other photos were read, which are asked about themselves
            self->m_photoPlaces = places;
            emit self->placeDetailsReady();
        }, Qt::QueuedConnection);
    });
}

void MapController::jumpToPlace(double lat, double lon, double zoom) {
    setCenterAndZoom(lat, lon, zoom);
}

QPointF MapController::toViewport(double lat, double lon) const {
    const double worldPx = kTileSizePx * std::pow(2.0, m_zoom);
    const double dx = lonToWorldX(lon) - lonToWorldX(m_centerLon);
    return {m_viewportWidth * 0.5 + (dx - std::round(dx)) * worldPx,
            m_viewportHeight * 0.5 + (latToWorldY(lat) - latToWorldY(m_centerLat)) * worldPx};
}

} // namespace chitra
