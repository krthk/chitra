// Interactive geospatial clustering and Slippy Map projection controller for MapView.qml.
//
// Keeps zero geospatial data in RAM until Map view is opened, loads coordinates off the
// GUI thread via QThreadPool, maintains stable QAbstractListModels of visible tiles, labels
// and pins (preventing delegate destroy/recreate flicker during pan/zoom), anchors clusters to
// world coordinates so panning never jitters, and exposes offline place search + reverse
// geocoding backed by the shared Basemap.

#pragma once

#include <QAbstractListModel>
#include <QObject>
#include <QPointF>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVector>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

#include "types.h"

class QThreadPool;

namespace chitra {

class Basemap;
class MapTileProvider;
class Regions;

struct MapTileEntry {
    int z = 0;
    int tx = 0;       // unwrapped horizontal tile index (unique across world wraps)
    int x = 0;        // wrapped [0, 2^z)
    int y = 0;        // [0, 2^z)
    double screenX = 0.0;
    double screenY = 0.0;
    double tileSize = 256.0;
    QString tileKey;
    bool retained = false;
};

// Stable tile list model: keeps existing tile delegates alive across pan/zoom frames
// and updates only their screen coordinates via dataChanged (zero reload flicker).
class MapTileModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        ZRole = Qt::UserRole + 1,
        XRole,
        YRole,
        ScreenXRole,
        ScreenYRole,
        TileSizeRole,
        TileKeyRole,
        RetainedRole,
    };

    explicit MapTileModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void syncTiles(QVector<MapTileEntry> nextTiles);
    void clear();

private:
    QVector<MapTileEntry> m_tiles;
};

struct MapLabelEntry {
    QString key; // stable identity across pan frames
    int kind = 0;
    int sizeClass = 0;
    double screenX = 0.0;
    double screenY = 0.0;
    QString text;
};

// Stable screen-space label list model: keeps Qt Quick Text delegates alive across
// pan frames and updates only screenX/screenY via dataChanged.
class MapLabelModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        KindRole = Qt::UserRole + 1,
        SizeClassRole,
        ScreenXRole,
        ScreenYRole,
        TextRole,
    };

    explicit MapLabelModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void syncLabels(QVector<MapLabelEntry> nextLabels);
    void clear();

private:
    QVector<MapLabelEntry> m_labels;
};

struct MapPinEntry {
    QString key;          // the cover photo's composite key: the pin's identity
    int clusterIndex = 0; // what activateCluster() takes
    double screenX = 0.0;
    double screenY = 0.0;
    int count = 0;
    QString coverThumbUrl;
    QString coverFilename;
    double focusX = 0.5; // where the picture is cropped around (#843)
    double focusY = 0.5;
    bool isVideo = false;
    bool selected = false;
};

// Stable pin list model: a pin keeps its delegate, and so its loaded thumbnail, for as long
// as its cover photo stays on the map.
class MapPinModel : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles {
        KeyRole = Qt::UserRole + 1,
        ClusterIndexRole,
        ScreenXRole,
        ScreenYRole,
        CountRole,
        CoverThumbUrlRole,
        CoverFilenameRole,
        FocusXRole,
        FocusYRole,
        IsVideoRole,
        SelectedRole,
    };

    explicit MapPinModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    void syncPins(QVector<MapPinEntry> nextPins);
    void clear();

private:
    QVector<MapPinEntry> m_pins;
};

class MapController : public QObject {
    Q_OBJECT
    Q_PROPERTY(double centerLat READ centerLat NOTIFY viewportChanged)
    Q_PROPERTY(double centerLon READ centerLon NOTIFY viewportChanged)
    Q_PROPERTY(double zoom READ zoom NOTIFY viewportChanged)
    Q_PROPERTY(double viewportWidth READ viewportWidth WRITE setViewportWidth NOTIFY viewportChanged)
    Q_PROPERTY(double viewportHeight READ viewportHeight WRITE setViewportHeight NOTIFY viewportChanged)
    Q_PROPERTY(double bottomInset READ bottomInset WRITE setBottomInset NOTIFY bottomInsetChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY dataChanged)
    Q_PROPERTY(int totalGeoCount READ totalGeoCount NOTIFY dataChanged)
    Q_PROPERTY(int visiblePhotoCount READ visiblePhotoCount NOTIFY clustersChanged)
    Q_PROPERTY(QObject *tileModel READ tileModel CONSTANT)
    Q_PROPERTY(QObject *labelModel READ labelModel CONSTANT)
    Q_PROPERTY(QObject *pinModel READ pinModel CONSTANT)
    Q_PROPERTY(bool drawerOpen READ drawerOpen NOTIFY drawerChanged)
    Q_PROPERTY(QString drawerTitle READ drawerTitle NOTIFY drawerChanged)
    Q_PROPERTY(QString drawerSubtitle READ drawerSubtitle NOTIFY drawerChanged)
    Q_PROPERTY(QVariantList drawerPhotos READ drawerPhotos NOTIFY drawerChanged)
    Q_PROPERTY(QString scaleBarText READ scaleBarText NOTIFY viewportChanged)
    Q_PROPERTY(double scaleBarPixels READ scaleBarPixels NOTIFY viewportChanged)

public:
    static constexpr double kMinZoom = 1.5;
    static constexpr double kMaxZoom = 11.5;
    static constexpr double kTileSizePx = 256.0;
    static constexpr double kClusterCellPx = 74.0;
    static constexpr double kMinPinSeparationPx = 64.0;

    explicit MapController(const QString &dbPath,
                           QThreadPool *ioPool,
                           QObject *parent = nullptr);
    ~MapController() override;

    void setTileProvider(MapTileProvider *provider);
    Basemap *basemap() const;

    // Web Mercator projection helpers (public for deterministic unit tests).
    static double lonToWorldX(double lon);
    static double latToWorldY(double lat);
    static double worldXToLon(double wx);
    static double worldYToLat(double wy);
    static double wrapLon(double lon);

    double centerLat() const { return m_centerLat; }
    double centerLon() const { return m_centerLon; }
    double zoom() const { return m_zoom; }
    double minimumZoom() const;
    double viewportWidth() const { return m_viewportWidth; }
    double viewportHeight() const { return m_viewportHeight; }
    double bottomInset() const { return m_bottomInset; }
    bool loading() const { return m_loading; }
    int totalGeoCount() const { return int(m_points.size()); }
    int visiblePhotoCount() const { return m_visiblePhotoCount; }
    QObject *tileModel() { return &m_tileModel; }
    QObject *labelModel() { return &m_labelModel; }
    QObject *pinModel() { return &m_pinModel; }
    bool drawerOpen() const { return m_drawerOpen; }
    QString drawerTitle() const { return m_drawerTitle; }
    QString drawerSubtitle() const { return m_drawerSubtitle; }
    QVariantList drawerPhotos() const { return m_drawerPhotos; }
    QString scaleBarText() const { return m_scaleBarText; }
    double scaleBarPixels() const { return m_scaleBarPixels; }

    void setViewportWidth(double w);
    void setViewportHeight(double h);
    void setBottomInset(double inset);

    Q_INVOKABLE void setDisplayMetrics(double viewportWidth, double viewportHeight, double devicePixelRatio);

    // Loads geotagged assets off the GUI thread (or reloads after sync updates locations).
    void loadFromCatalog(bool autoFit = true, Library library = Library::Both);
    // Directly populates points in tests without spawning background DB reads. Each has its coverScore, or none has.
    void setGeoAssetsForTest(QVector<GeoAsset> assets, bool autoFit = true);
    // Drops in-RAM geo index, tile model, & clusters when Map view closes or app hides.
    void clear();

    Q_INVOKABLE void panByPixels(double dx, double dy);
    Q_INVOKABLE void zoomAt(double deltaZoom, double anchorX, double anchorY);
    Q_INVOKABLE void finishTileTransition(int tileZoom);
    Q_INVOKABLE void zoomIn();
    Q_INVOKABLE void zoomOut();
    Q_INVOKABLE void setCenterAndZoom(double lat, double lon, double zoom);
    Q_INVOKABLE void fitAllPhotos();
    Q_INVOKABLE void fitBounds(double minLat, double maxLat, double minLon, double maxLon);
    Q_INVOKABLE void activateCluster(int clusterIndex);
    Q_INVOKABLE void openVisiblePhotosDrawer();
    Q_INVOKABLE void closeDrawer();
    void pruneDrawerAsset(const QString &compositeKey);
    // Asks for the pins' thumbnails once more, for when the last ask could not be served.
    void requestThumbnailsAgain();
    Q_INVOKABLE void openDrawerPhoto(int index);
    // Loads the outlines that say where a search result is, and finds the places with photos, off the GUI
    // thread; emits placeDetailsReady() when searchPlaces() has them. They are dropped by clear().
    Q_INVOKABLE void preparePlaceSearch();
    // Basemap::searchPlaces() with a "detail" that tells places of one name apart
    // ("Nevada, United States"), empty until the outlines are loaded. From then on, a town that
    // the map data has twice is listed once, places with photos come before others as good a match,
    // and groups of countries or states (Europe) are listed, of kind "region". When nothing matches: the
    // few places that differ by a typo.
    Q_INVOKABLE QVariantList searchPlaces(const QString &query) const;
    Q_INVOKABLE void jumpToPlace(double lat, double lon, double zoom);
    // Where a place is in the viewport, in the copy of the world closest to its middle. It changes with viewportChanged().
    Q_INVOKABLE QPointF toViewport(double lat, double lon) const;

signals:
    void viewportChanged();
    void bottomInsetChanged();
    void dataChanged();
    void clustersChanged();
    void drawerChanged();
    void placeDetailsReady();
    void openViewerRequested(const QStringList &compositeKeys, int startIndex);
    // All the photos the pins (or the open drawer) show, once for each set of them.
    void mapThumbnailsNeeded(const QStringList &compositeKeys, bool drawer);

private:
    // World to screen at the current center, zoom and size.
    struct Projection;
    // The part of the world in view, to test many photos against.
    struct ViewWindow;

    struct PhotoPlaces;
    void findPhotoPlaces(); // of the photos now, for m_photoPlaces
    QVariantList groupsCalled(const QString &query, bool guess) const;

    // A rectangle of grid squares. It may run across the date line.
    struct CellRegion {
        int grid = 0; // squares across the world; 0 = no region
        int x0 = 0;   // in [0, grid)
        int y0 = 0;
        int w = 0;
        int h = 0;

        // Both ends included; left and right may lie outside the world.
        static CellRegion between(int grid, int left, int right, int top, int bottom);
        bool holds(const CellRegion &other) const;
    };

    // The photos in one square of the world-anchored grid.
    struct Cell {
        double sumWX = 0.0;
        double sumWY = 0.0;
        double sumLat = 0.0;
        double sumLon = 0.0;
        double minLat = 90.0;
        double maxLat = -90.0;
        double minLon = 180.0;
        double maxLon = -180.0;
        int count = 0;
        int cover = -1; // the best cover of its photos (betterCover)
    };

    struct Cluster {
        double lat = 0.0;
        double lon = 0.0;
        double screenX = 0.0;
        double screenY = 0.0;
        double minLat = 0.0;
        double maxLat = 0.0;
        double minLon = 0.0;
        double maxLon = 0.0;
        int count = 0;
        int cover = -1;     // the point whose picture stands for them (#843)
        QVector<int> cells; // indices into m_cells
    };

    void applyLoadedAssets(QVector<GeoAsset> assets, bool autoFit);
    void openOn(const std::optional<GeoBounds> &bounds);
    void wasSentElsewhere();
    void fitView(GeoBounds bounds);
    void setLoading(bool loading);
    void recomputeViewport();
    void recomputeTiles();
    void recomputeLabels();
    void recomputeScaleBar();
    void recomputeClusters();
    Projection projection() const;
    void buildCells(const CellRegion &region);
    void releaseCells();
    // Whether point a is the better cover of the two: of equals the newest, which comes first in m_points.
    bool betterCover(int a, int b) const {
        const int x = m_points.at(a).coverScore, y = m_points.at(b).coverScore;
        return x != y ? x > y : a < b;
    }
    // The cluster's point indices, newest first. Reads every point, so only for a click.
    QVector<int> pointsOf(const Cluster &cluster) const;
    void openDrawerWithIndices(const QVector<int> &indices, const QString &title,
                               const QString &subtitle = QString());
    QString formatDateSpan(const QVector<int> &indices) const;
    QVariantMap pointToDrawerVariant(int pointIndex) const;
    // How good each is as the cover of its cluster, once for the load: the index has the looks. Not for the GUI thread.
    static void scoreCovers(QVector<GeoAsset> &assets, const QString &dataDir, const std::function<bool()> &stopped);
    QString thumbUrlForAsset(const GeoAsset &asset) const;

    QString m_dbPath;
    QThreadPool *m_ioPool = nullptr;
    MapTileProvider *m_tileProvider = nullptr; // non-owning
    std::shared_ptr<Regions> m_regions; // while Places is open and its search was used
    std::shared_ptr<const PhotoPlaces> m_photoPlaces; // the same; null until found

    double m_centerLat = 20.0;
    double m_centerLon = 0.0;
    double m_zoom = 2.5;
    double m_viewportWidth = 900.0;
    double m_viewportHeight = 620.0;
    double m_devicePixelRatio = 1.0;
    double m_bottomInset = 0.0;

    bool m_loading = false;
    bool m_hasFittedOnce = false;
    // Places was opened and is to show all photos, but where they are isn't read yet: nothing is drawn,
    // as it would be of another place.
    bool m_fitPending = false;
    // What the map was fitted to as it opened. Kept until it is moved, or the photos are here and the
    // view has said its size, whichever of these two is later. The view says it only if it differs from
    // the last visit's, so without that the first resize still fits the map.
    std::optional<GeoBounds> m_openedOn;
    bool m_sized = false; // the view has said its size since Places was opened
    std::atomic<int> m_loadGen{0};

    QVector<GeoAsset> m_points; // newest first
    // Where each point is in the world, in 2^32nds of its width: whole numbers that wrap at the
    // date line as longitude does, and that are quick to go through for every photo.
    QVector<quint32> m_worldX, m_worldY;
    int m_loads = 0; // how often photos were loaded: part of a thumbnail's address
    qint64 m_pointsRevision = 0; // CatalogDb::revision() m_points were read at, 0 if not known
    Library m_pointsLibrary = Library::Both;
    // The grid the pins are made from. It depends on the zoom only, and is built for the view and
    // some way around it, so most pans reuse it.
    QVector<Cell> m_cells;
    QVector<int> m_pointCell; // the cell of each point, -1 outside m_cellRegion
    CellRegion m_cellRegion;  // what m_cells covers
    QVector<Cluster> m_clusters;
    MapPinModel m_pinModel;
    QStringList m_requestedCovers; // the covers last asked for in mapThumbnailsNeeded, sorted
    MapTileModel m_tileModel;
    QVector<MapTileEntry> m_activeTiles;
    QVector<MapTileEntry> m_retainedTiles;
    double m_activeTileCenterX = 0.5;
    double m_retainedTileCenterX = 0.5;
    MapLabelModel m_labelModel;
    int m_visiblePhotoCount = 0;

    QString m_scaleBarText;
    double m_scaleBarPixels = 80.0;

    bool m_drawerOpen = false;
    QString m_drawerTitle;
    QString m_drawerSubtitle;
    QStringList m_drawerKeys;
    QVariantList m_drawerPhotos;
    QString m_selectedClusterCoverKey;
};

} // namespace chitra
