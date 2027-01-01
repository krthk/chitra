// Tiles of the offline basemap for Places, drawn on threads. The basemap isn't loaded until the map or the Info panel
// asks for a tile or a place.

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
    static constexpr qint64 kMinMemCacheBytes = 12LL * 1024LL * 1024LL;
    static constexpr qint64 kDefaultMemCacheBytes = 24LL * 1024LL * 1024LL;
    static constexpr qint64 kMaxMemCacheBytes = 48LL * 1024LL * 1024LL;

    explicit MapTileProvider(const QString &basemapPath = QString());
    ~MapTileProvider() override;

    // Scales the decoded tile cache to ~1.5 full viewports at the display's physical resolution.
    void setViewportPixels(int widthPx, int heightPx);
    qint64 memCacheBudget() const;

    // Where the map looks, in tiles of level z. A free thread draws the best tile for where the map looks by then: those in
    // view first, from the middle out, then the ring kept for panning, then another level's.
    void setViewFocus(int z, double centerX, double centerY, double halfWidth, double halfHeight);
    // The higher, the sooner. Public for unit tests.
    int renderPriority(int z, int x, int y) const;
    // The threads that draw tiles. Public for unit tests.
    QThreadPool *renderPool() { return &m_renderPool; }

    // Shared lazily-loaded Basemap instance (for screen-space labels, search, reverse geocoding).
    Basemap *basemap() const { return m_basemap.get(); }

    // Draws nothing more, and returns once no thread is drawing. Called before the window goes: the engine's image reader
    // can leave the last responses it asked for behind, and each holds the provider, so it may never be destroyed.
    void stop();
    bool stopped() const { return m_stopping.load(); } // for tests: stop() has begun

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

    struct PendingTile {
        QString key;
        TileCoord coord;
        int pixelSize = 0;
    };

    static TileCoord parseTileId(const QString &id);
    int priorityLocked(int z, int x, int y) const;
    // Draws the tile that is wanted most of those waiting, if any.
    void renderNext();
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
    // Asked for and not begun. One renderNext() is queued for each.
    QVector<PendingTile> m_pending;

    QThreadPool m_renderPool;
};

} // namespace chitra
