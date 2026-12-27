// Async Slippy Map tile provider backed by the bundled offline Natural Earth +
// GeoNames basemap.
//
// Zero startup cost: the basemap is not loaded until Map view or Info panel
// actually requests a tile or place lookup.

#pragma once

#include <QCache>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QPointer>
#include <QQuickAsyncImageProvider>
#include <QString>
#include <QThreadPool>

#include <atomic>
#include <memory>

namespace chitra {

class Basemap;
class MapTileProvider;

class MapTileResponse : public QQuickImageResponse {
    Q_OBJECT
public:
    explicit MapTileResponse(MapTileProvider *provider, QString key);
    ~MapTileResponse() override;

    QQuickTextureFactory *textureFactory() const override;
    QString errorString() const override { return m_error; }
    void cancel() override;

    void finishWithImage(QImage image);
    void finishEmpty(const QString &error = QString());

private:
    QPointer<MapTileProvider> m_provider;
    QString m_key;
    QImage m_image;
    QString m_error;
    std::atomic<bool> m_cancelled{false};
    std::atomic<bool> m_finished{false};
};

class MapTileProvider : public QQuickAsyncImageProvider {
    Q_OBJECT
public:
    static constexpr qint64 kMinMemCacheBytes = 24LL * 1024LL * 1024LL;
    static constexpr qint64 kDefaultMemCacheBytes = 48LL * 1024LL * 1024LL;
    static constexpr qint64 kMaxMemCacheBytes = 96LL * 1024LL * 1024LL;

    explicit MapTileProvider(const QString &basemapPath = QString());
    ~MapTileProvider() override;

    // Scales the decoded tile cache to ~3 full viewports at the display's physical resolution.
    void setViewportPixels(int widthPx, int heightPx);

    // Where the map looks, in tiles of level z (halves of the view's width and height included).
    // Tiles asked for are drawn in the order the eye wants them: those in view first, from the
    // middle out, then the ring kept around the view for panning, then another level's.
    void setViewFocus(int z, double centerX, double centerY, double halfWidth, double halfHeight);
    // The higher, the sooner. Public for unit tests.
    int renderPriority(int z, int x, int y) const;

    // Shared lazily-loaded Basemap instance (for screen-space labels, search, reverse geocoding).
    Basemap *basemap() const { return m_basemap.get(); }

    // Drops decoded tile cache AND unloads the basemap index/labels (0 idle RSS).
    void clearMemoryCache();

    QQuickImageResponse *requestImageResponse(const QString &id, const QSize &requestedSize) override;

    // Called by MapTileResponse on cancel/destruction.
    void detachWaiter(const QString &key, MapTileResponse *response);

    // Public for unit tests.
    static int snapTilePixels(const QSize &requestedSize);

private:
    struct TileCoord {
        QString style;
        int z = 0;
        int x = 0;
        int y = 0;
        bool valid = false;
    };

    static TileCoord parseTileId(const QString &id);
    void renderAndDeliver(const QString &key, const TileCoord &coord, int pixelSize);
    void deliverTile(const QString &key, const QImage &image);

    std::atomic<bool> m_stopping{false};
    std::unique_ptr<Basemap> m_basemap;

    mutable QMutex m_mutex;
    int m_focusZ = -1;
    double m_focusX = 0.0;
    double m_focusY = 0.0;
    double m_focusHalfWidth = 0.0;
    double m_focusHalfHeight = 0.0;
    qint64 m_memCacheBudget = kDefaultMemCacheBytes;
    QCache<QString, QImage> m_memCache;
    // Responses that are alive: each one detaches itself before it is destroyed.
    QHash<QString, QList<MapTileResponse *>> m_waiters;

    QThreadPool m_renderPool;
};

} // namespace chitra
