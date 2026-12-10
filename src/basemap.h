// Bundled offline vector basemap reader and Slippy Map tile renderer.
//
// Reads the pre-compiled Natural Earth pyramid (share/basemap/world.cbm) lazily on
// first tile render — zero startup cost, zero network traffic, and zero RSS when
// Places is not open (call clearCache() / unload() on close).

#pragma once

#include <QCache>
#include <QImage>
#include <QMutex>
#include <QString>
#include <QVector>

#include <cstdint>
#include <memory>

namespace chitra {

class Basemap {
public:
    static constexpr int kDefaultTilePixels = 512; // 2x retina tiles for crisp lines and text
    static constexpr qint64 kDecodedTileCacheBytes = 8LL * 1024LL * 1024LL;

    enum Layer : quint8 {
        LayerLand = 0,
        LayerUrban = 1,
        LayerLake = 2,
        LayerRiver = 3,
        LayerRoad = 4,
        LayerState = 5,
        LayerCountry = 6,
    };

    enum LabelKind : quint8 {
        LabelCountry = 0,
        LabelState = 1,
        LabelCity = 2,
    };

    explicit Basemap(QString filePath = QString());
    ~Basemap();

    // Locates share/basemap/world.cbm via CHITRA_BASEMAP_PATH, installed prefix,
    // build/source directories, or XDG data dirs. Returns empty if not found.
    static QString findBasemapFile(const QString &appDir = QString());

    // Ensures header, tile index, and label table are loaded. Thread-safe.
    bool ensureLoaded();
    bool isValid() const;
    QString filePath() const;

    // Renders a Slippy Map tile (style = "dark" or "light") at (z, x, y).
    // Returns a null QImage if the basemap is missing or corrupt. Thread-safe.
    QImage renderTile(const QString &style, int z, int x, int y,
                      int pixelSize = kDefaultTilePixels);

    // Drops cached decoded vector tiles (keeps header/labels if still in Map view).
    void clearCache();
    // Drops everything (decoded tiles, index, labels) for 0 bytes idle RSS.
    void unload();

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

    struct Label {
        quint8 kind = 0;
        quint8 sizeClass = 0;
        quint16 zoomMask = 0;
        quint32 worldX = 0; // [0, 2^32)
        quint32 worldY = 0; // [0, 2^32)
        QString name;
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
    std::shared_ptr<const DecodedTile> loadSourceTile(int levelIdx, int srcX, int srcY);
    static std::shared_ptr<DecodedTile> decodeTileBlob(const QByteArray &raw);

    QString m_configuredPath;
    mutable QMutex m_mutex;
    QString m_filePath;
    bool m_loadAttempted = false;
    bool m_valid = false;
    int m_extent = 4096;
    int m_buffer = 128;
    QVector<LevelIndex> m_levels;
    QVector<Label> m_labels; // sorted by worldX

    QCache<quint64, std::shared_ptr<const DecodedTile>> m_tileCache;
};

} // namespace chitra
