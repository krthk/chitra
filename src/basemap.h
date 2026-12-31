// Reads the offline basemap (CBM2: Natural Earth and GeoNames; :/basemap/world.cbm, or a file from
// CHITRA_BASEMAP_PATH or a share folder) on first use, and draws Slippy Map tiles from it. unload() when Places closes.

#pragma once

#include <atomic>
#include <QByteArrayView>
#include <QCache>
#include <QImage>
#include <QMutex>
#include <QString>
#include <QVariantList>
#include <QVector>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include "placedata.h"

namespace chitra {

class Basemap {
public:
    static constexpr int kDefaultTilePixels = 512;
    static constexpr qint64 kDecodedTileCacheBytes = 8LL * 1024LL * 1024LL;
    static constexpr qint64 kReliefTileCacheBytes = 4LL * 1024LL * 1024LL;

    enum Layer : quint8 {
        LayerBathy200 = 0,
        LayerBathy2000 = 1,
        LayerBathy4000 = 2,
        LayerLand = 3,
        LayerGlacier = 4,
        LayerUrban = 5,
        LayerLake = 6,
        LayerRiver = 7,
        LayerRoad = 8,
        LayerState = 9,
        LayerCountry = 10,
    };

    enum LabelKind : quint8 {
        LabelCountry = 0,
        LabelState = 1,
        LabelCity = 2,
        LabelMarine = 3,
        LabelLandform = 4,
    };

    struct LabelItem {
        quint8 kind = 0;
        quint8 sizeClass = 0;
        double worldX = 0.0; // [0, 1)
        double worldY = 0.0; // [0, 1)
        QString name;
    };

    explicit Basemap(QString filePath = QString());
    ~Basemap();

    // Locates world.cbm via CHITRA_BASEMAP_PATH, external share/stage dirs,
    // or the embedded :/basemap/world.cbm resource.
    static QString findBasemapFile(const QString &appDir = QString());

    bool ensureLoaded();
    bool isValid() const;
    QString filePath() const;

    // Renders a Slippy Map vector + shaded-relief tile (without labels, which are
    // rendered at native screen DPR by MapLabel.qml). Thread-safe.
    QImage renderTile(const QString &style, int z, int x, int y,
                      int pixelSize = kDefaultTilePixels);

    // Returns collision-free labels visible in the given Web Mercator viewport.
    QVector<LabelItem> visibleLabels(double centerWorldX, double centerWorldY, double zoom,
                                     double viewportWidth, double viewportHeight);

    // A city or town on a map around a spot, in pixels right of and below it.
    struct TownOnMap {
        QString name;
        quint8 sizeClass = 0;
        double x = 0.0;
        double y = 0.0;
    };
    // Those on a map of that size around a spot, some 20 and at most some 100 in the Info panel: the larger first, and
    // of those alike what a map further out would show. The names may overlap.
    QVector<TownOnMap> townsAround(double lat, double lon, int zoom, double width, double height);

    // How far from a place the city or town it is named after can be.
    static constexpr double kMaxNamedKm = 90.0;
    // Offline reverse geocoding: the city or town (within maxKm) a place is best named after, or
    // state/country. A city counts as nearer by as far as it reaches from its point on the map.
    QString nearestPlaceName(double lat, double lon, double maxKm = kMaxNamedKm);
    // The city or town nearestPlaceName() names a place after; empty where it names a state or country.
    QString nearestTownName(double lat, double lon, double maxKm = kMaxNamedKm);
    // Every city and town, whose name (UTF-8) lasts as long as the call. Don't ask the map anything meanwhile.
    void eachTown(const std::function<void(QByteArrayView name, double lat, double lon, double reachKm)> &found);
    // Those of exactly that name, which several towns can have: a place that nearestTownName() names so is named after
    // the one whose edge is nearest.
    QVector<MapTown> townsNamed(const QString &name);
    // A city of the map's largest size class (some 200) of exactly that name, as placeKey() compares it.
    std::optional<MapTown> majorCity(const QString &name);
    // Those whose point is at most that far away.
    QVector<MapTown> townsWithin(double lat, double lon, double km);
    // Which labels the names above come from (a hash): another map may name a place otherwise. Empty
    // when there is no map.
    QByteArray labelsDigest();

    // Whether there are photos at a country's, state's or city's label. Called with the map locked.
    using PhotosAt = std::function<bool(LabelKind kind, double lat, double lon, double reachKm)>;
    // Offline place search across countries, states, and cities, as the user types, without regard to accents: a name
    // that has the letters anywhere matches. Best first by "score", labelScore(); of places alike in that, those with
    // photos ("photos"), if it can be told: only the first kMostAsked are asked for theirs. Then the largest.
    QVariantList searchPlaces(const QString &query, int limit = 8, const PhotosAt &photosAt = {});
    // Those whose name is a typo or two away, for a name that searchPlaces() has nothing for: "score" is how many.
    QVariantList guessPlaces(const QString &query, int limit = 5, const PhotosAt &photosAt = {});
    static constexpr int kMostAsked = 256; // the map has 71 places called Santa Cruz
    // The one place a finished name means, as searchPlaces() lists it; empty when there is none.
    // Small towns aren't asked: a hamlet mustn't stand for a city that goes by the same name.
    QVariantMap findPlace(const QString &name, PlaceMatch match);
    // The small town of exactly that name, the widest first, for a name nothing else knows.
    QVariantMap findTown(const QString &name);

    void unload();

    // For tests: fills each polygon feature whole, as one path. The pieces and bands it is drawn in
    // otherwise are there for speed and have to give the same picture.
    void setWholeFills(bool whole);

private:
    struct TileEntry {
        quint32 key = 0; // x | (y << 16)
        quint32 offset = 0;
        quint32 length = 0;
    };

    struct LevelIndex {
        int zoom = 0;
        QVector<TileEntry> tiles; // sorted by key
    };

    struct Feature {
        quint8 layer = 0;
        quint8 minZoomTenths = 0;
        quint8 kind = 0;
        qint16 minX = 0;
        qint16 minY = 0;
        qint16 maxX = 0;
        qint16 maxY = 0;
        QVector<QVector<QPointF>> parts;
    };

    struct DecodedTile {
        QVector<Feature> features;
        qint64 approxBytes = 1024;
    };

    bool loadLocked();
    void clearLocked();
    QString nearestName(double lat, double lon, double maxKm, bool regions);
    enum class Labels { Main, Towns, All };
    // The places whose name (UTF-8) gets a score of 0 (best) or more.
    QVariantList rankedPlaces(Labels among, int limit,
                              const std::function<int(QByteArrayView)> &scoreOf, const PhotosAt &photosAt = {});
    template <typename Tile> using TileCache = QCache<quint64, std::shared_ptr<const Tile>>;
    // From the cache, or read from the file and made by `decode`, which says how many bytes it takes.
    template <typename Tile, typename Decode>
    std::shared_ptr<const Tile> tileAt(const QVector<LevelIndex> &levels, TileCache<Tile> &cache, int level, int x, int y,
                                       Decode decode);
    std::shared_ptr<const DecodedTile> loadSourceTile(int level, int x, int y);
    std::shared_ptr<const QImage> loadReliefTile(int level, int x, int y);
    static std::shared_ptr<DecodedTile> decodeTileBlob(const QByteArray &raw, bool pieces);

    QString m_configuredPath;
    mutable QMutex m_mutex;
    std::atomic<bool> m_wholeFills{false};
    QString m_filePath;
    bool m_loadAttempted = false;
    bool m_valid = false;
    int m_extent = 4096;
    QVector<LevelIndex> m_levels;
    QVector<LevelIndex> m_reliefLevels;
    // The labels stay as the file has them, and are read where they lie: a struct with a QString each
    // would take several times the memory. First the main ones, then the small towns, each group
    // sorted by worldX.
    QByteArray m_labelData;
    QVector<quint32> m_labelOffsets;
    int m_mainLabels = 0;
    QByteArray m_labelsDigest;

    TileCache<DecodedTile> m_tileCache;
    TileCache<QImage> m_reliefCache;
};

} // namespace chitra
