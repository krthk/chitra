// Interactive geospatial clustering and Slippy Map projection controller for MapView.qml.
//
// Keeps zero geospatial data in RAM until Map view is opened, loads coordinates off the
// GUI thread via QThreadPool, clusters visible photos dynamically in screen space without
// overlapping pins, and emits viewer requests when a single photo or cluster photo is opened.

#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVector>

#include <atomic>

#include "types.h"

class QThreadPool;

namespace chitra {

class MapTileProvider;

class MapController : public QObject {
    Q_OBJECT
    Q_PROPERTY(double centerLat READ centerLat NOTIFY viewportChanged)
    Q_PROPERTY(double centerLon READ centerLon NOTIFY viewportChanged)
    Q_PROPERTY(double zoom READ zoom NOTIFY viewportChanged)
    Q_PROPERTY(double viewportWidth READ viewportWidth WRITE setViewportWidth NOTIFY viewportChanged)
    Q_PROPERTY(double viewportHeight READ viewportHeight WRITE setViewportHeight NOTIFY viewportChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY dataChanged)
    Q_PROPERTY(int totalGeoCount READ totalGeoCount NOTIFY dataChanged)
    Q_PROPERTY(int visiblePhotoCount READ visiblePhotoCount NOTIFY clustersChanged)
    Q_PROPERTY(QVariantList clusters READ clusters NOTIFY clustersChanged)
    Q_PROPERTY(QVariantList visibleTiles READ visibleTiles NOTIFY viewportChanged)
    Q_PROPERTY(bool tilesEnabled READ tilesEnabled WRITE setTilesEnabled NOTIFY tilesEnabledChanged)
    Q_PROPERTY(bool hasCustomTileSource READ hasCustomTileSource NOTIFY tilesEnabledChanged)
    Q_PROPERTY(int tileRevision READ tileRevision NOTIFY tilesEnabledChanged)
    Q_PROPERTY(bool offline READ offline CONSTANT)
    Q_PROPERTY(bool drawerOpen READ drawerOpen NOTIFY drawerChanged)
    Q_PROPERTY(QString drawerTitle READ drawerTitle NOTIFY drawerChanged)
    Q_PROPERTY(QVariantList drawerPhotos READ drawerPhotos NOTIFY drawerChanged)

public:
    static constexpr double kMinZoom = 1.5;
    static constexpr double kMaxZoom = 18.0;
    static constexpr double kTileSizePx = 256.0;
    static constexpr double kClusterCellPx = 74.0;
    static constexpr double kMinPinSeparationPx = 64.0;

    explicit MapController(const QString &dbPath,
                           const QString &dataDir,
                           QThreadPool *ioPool,
                           bool offline = false,
                           QObject *parent = nullptr);
    ~MapController() override;

    void setTileProvider(MapTileProvider *provider);

    // Web Mercator projection helpers (public for deterministic unit tests).
    static double lonToWorldX(double lon);
    static double latToWorldY(double lat);
    static double worldXToLon(double wx);
    static double worldYToLat(double wy);
    static double wrapLon(double lon);

    double centerLat() const { return m_centerLat; }
    double centerLon() const { return m_centerLon; }
    double zoom() const { return m_zoom; }
    double viewportWidth() const { return m_viewportWidth; }
    double viewportHeight() const { return m_viewportHeight; }
    bool loading() const { return m_loading; }
    int totalGeoCount() const { return int(m_points.size()); }
    int visiblePhotoCount() const { return m_visiblePhotoCount; }
    QVariantList clusters() const { return m_clustersList; }
    QVariantList visibleTiles() const { return m_visibleTiles; }
    bool tilesEnabled() const { return m_tilesEnabled; }
    bool hasCustomTileSource() const;
    int tileRevision() const { return m_tileRevision; }
    bool offline() const { return m_offline; }
    bool drawerOpen() const { return m_drawerOpen; }
    QString drawerTitle() const { return m_drawerTitle; }
    QVariantList drawerPhotos() const { return m_drawerPhotos; }

    void setViewportWidth(double w);
    void setViewportHeight(double h);
    void setTilesEnabled(bool enabled);

    // Loads geotagged assets off the GUI thread (or reloads after sync updates locations).
    void loadFromCatalog(bool includeLocal, bool autoFit = true);
    // Directly populates points in tests without spawning background DB reads.
    void setGeoAssetsForTest(QVector<GeoAsset> assets, bool autoFit = true);
    // Drops in-RAM geo index & clusters when Map view closes or app hides.
    void clear();

    Q_INVOKABLE void panByPixels(double dx, double dy);
    Q_INVOKABLE void zoomAt(double deltaZoom, double anchorX, double anchorY);
    Q_INVOKABLE void zoomIn();
    Q_INVOKABLE void zoomOut();
    Q_INVOKABLE void setCenterAndZoom(double lat, double lon, double zoom);
    Q_INVOKABLE void fitAllPhotos();
    Q_INVOKABLE void fitBounds(double minLat, double maxLat, double minLon, double maxLon);
    Q_INVOKABLE void activateCluster(int clusterIndex);
    Q_INVOKABLE void openVisiblePhotosDrawer();
    Q_INVOKABLE void closeDrawer();
    Q_INVOKABLE void openDrawerPhoto(int index);
    Q_INVOKABLE QStringList visibleCoverKeys() const;

signals:
    void viewportChanged();
    void dataChanged();
    void clustersChanged();
    void tilesEnabledChanged();
    void drawerChanged();
    void openViewerRequested(const QStringList &compositeKeys, int startIndex);
    void mapThumbnailsNeeded(const QStringList &compositeKeys);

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
        QVector<int> pointIndices; // ordered newest-first; [0] is cover photo
    };

    void applyLoadedAssets(QVector<GeoAsset> assets, bool autoFit);
    void recomputeViewport();
    void recomputeTiles();
    void recomputeClusters();
    void openDrawerWithIndices(const QVector<int> &indices, const QString &title);
    QVariantMap pointToDrawerVariant(int pointIndex) const;
    static QString thumbUrlForAsset(const GeoAsset &asset);

    QString m_dbPath;
    QString m_dataDir;
    QThreadPool *m_ioPool = nullptr;
    MapTileProvider *m_tileProvider = nullptr; // non-owning
    bool m_offline = false;
    bool m_tilesEnabled = true;
    int m_tileRevision = 0;

    double m_centerLat = 20.0;
    double m_centerLon = 0.0;
    double m_zoom = 2.5;
    double m_viewportWidth = 900.0;
    double m_viewportHeight = 620.0;

    bool m_loading = false;
    bool m_hasFittedOnce = false;
    std::atomic<int> m_loadGen{0};

    QVector<IndexedPoint> m_points;
    QVector<Cluster> m_clusters;
    QVariantList m_clustersList;
    QVariantList m_visibleTiles;
    int m_visiblePhotoCount = 0;

    bool m_drawerOpen = false;
    QString m_drawerTitle;
    QStringList m_drawerKeys;
    QVariantList m_drawerPhotos;
    QString m_selectedClusterCoverKey;
};

} // namespace chitra
