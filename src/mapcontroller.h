// Interactive geospatial clustering and Slippy Map projection controller for MapView.qml.
//
// Keeps zero geospatial data in RAM until Map view is opened, loads coordinates off the
// GUI thread via QThreadPool, maintains a stable QAbstractListModel of visible tiles
// (preventing delegate destroy/recreate flicker during pan/zoom), anchors clusters to
// world coordinates so panning never jitters, and exposes offline place search + reverse
// geocoding backed by the shared Basemap.

#pragma once

#include <QAbstractListModel>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVector>

#include <atomic>
#include <functional>
#include <memory>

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
    Q_PROPERTY(QVariantList clusters READ clusters NOTIFY clustersChanged)
    Q_PROPERTY(QVariantList visibleTiles READ visibleTiles NOTIFY viewportChanged)
    Q_PROPERTY(QObject *tileModel READ tileModel CONSTANT)
    Q_PROPERTY(QObject *labelModel READ labelModel CONSTANT)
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
    QVariantList clusters() const { return m_clustersList; }
    QVariantList visibleTiles() const { return m_visibleTiles; }
    QObject *tileModel() { return &m_tileModel; }
    QObject *labelModel() { return &m_labelModel; }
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
    Q_INVOKABLE void openDrawerPhoto(int index);
    // Loads the outlines that say where a search result is, off the GUI thread; emits
    // placeDetailsReady() when searchPlaces() has them. They are dropped by clear().
    Q_INVOKABLE void preparePlaceSearch();
    // Basemap::searchPlaces() with a "detail" that tells places of one name apart
    // ("Nevada, United States"), empty until the outlines are loaded. From then on, a town that
    // the map data has twice is listed once.
    Q_INVOKABLE QVariantList searchPlaces(const QString &query) const;
    Q_INVOKABLE void jumpToPlace(double lat, double lon, double zoom);

signals:
    void viewportChanged();
    void bottomInsetChanged();
    void dataChanged();
    void clustersChanged();
    void drawerChanged();
    void placeDetailsReady();
    void openViewerRequested(const QStringList &compositeKeys, int startIndex);
    void mapThumbnailsNeeded(const QStringList &compositeKeys, bool drawer);

private:
    struct IndexedPoint {
        GeoAsset asset;
        double worldX = 0.5;
        double worldY = 0.5;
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
        QVector<int> pointIndices;
        int cover = -1; // the point whose picture stands for them (#843)
    };

    void applyLoadedAssets(QVector<GeoAsset> assets, bool autoFit);
    void setLoading(bool loading);
    void recomputeViewport();
    void recomputeTiles();
    void recomputeLabels();
    void recomputeScaleBar();
    void recomputeClusters();
    void openDrawerWithIndices(const QVector<int> &indices, const QString &title,
                               const QString &subtitle = QString());
    QString formatDateSpan(const QVector<int> &indices) const;
    QVariantMap pointToDrawerVariant(int pointIndex) const;
    // How good each is as the cover of its cluster, once for the load: the index has the looks. Not for the GUI thread.
    static void scoreCovers(QVector<GeoAsset> &assets, const QString &dataDir, const std::function<bool()> &stopped);
    static QString thumbUrlForAsset(const GeoAsset &asset);

    QString m_dbPath;
    QThreadPool *m_ioPool = nullptr;
    MapTileProvider *m_tileProvider = nullptr; // non-owning
    std::shared_ptr<Regions> m_regions; // while Places is open and its search was used

    double m_centerLat = 20.0;
    double m_centerLon = 0.0;
    double m_zoom = 2.5;
    double m_viewportWidth = 900.0;
    double m_viewportHeight = 620.0;
    double m_devicePixelRatio = 1.0;
    double m_bottomInset = 0.0;

    bool m_loading = false;
    bool m_hasFittedOnce = false;
    std::atomic<int> m_loadGen{0};

    QVector<IndexedPoint> m_points;
    qint64 m_pointsRevision = 0; // CatalogDb::revision() m_points were read at, 0 if not known
    Library m_pointsLibrary = Library::Both;
    QVector<Cluster> m_clusters;
    QVariantList m_clustersList;
    QVariantList m_visibleTiles;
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
