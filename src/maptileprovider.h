// Async Slippy Map tile provider backed by the bundled offline Natural Earth +
// GeoNames basemap, with optional user-configured online tile URL support.
//
// Zero startup cost: neither the basemap nor the optional network thread is
// initialized until Map view actually requests a tile.

#pragma once

#include <QCache>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QQuickAsyncImageProvider>
#include <QSet>
#include <QString>
#include <QThread>
#include <QThreadPool>

#include <atomic>
#include <memory>

class QNetworkAccessManager;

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

    explicit MapTileProvider(const QString &cacheRoot,
                             bool offline = false,
                             const QString &customUrlTemplate = QString(),
                             const QString &basemapPath = QString());
    ~MapTileProvider() override;

    void setTilesEnabled(bool enabled);
    bool tilesEnabled() const { return m_tilesEnabled.load(); }

    void setCustomUrlTemplate(const QString &urlTemplate);
    QString customUrlTemplate() const;
    bool hasCustomUrlTemplate() const;

    // Scales the decoded tile cache to ~3 full viewports at the display's physical resolution.
    void setViewportPixels(int widthPx, int heightPx);

    // Shared lazily-loaded Basemap instance (for screen-space labels, search, reverse geocoding).
    Basemap *basemap() const { return m_basemap.get(); }

    // Drops decoded tile cache AND unloads the basemap index/labels (0 idle RSS).
    void clearMemoryCache();

    QQuickImageResponse *requestImageResponse(const QString &id, const QSize &requestedSize) override;

    // Called by MapTileResponse on cancel/destruction.
    void detachWaiter(const QString &key, MapTileResponse *response);

    // Public for unit tests.
    static int snapTilePixels(const QSize &requestedSize);
    QString tileDiskPath(const QString &style, int z, int x, int y) const;
    QString tileUrl(const QString &style, int z, int x, int y) const;

private:
    struct TileCoord {
        QString style;
        int z = 0;
        int x = 0;
        int y = 0;
        bool valid = false;
    };

    static TileCoord parseTileId(const QString &id);
    static QString customUrlNamespace(const QString &urlTemplate);
    void ensureNetworkWorker();
    void startNetworkFetch(const QString &key, const TileCoord &coord, int pixelSize,
                           const QString &urlStr, const QString &diskPath);
    void renderOfflineAndDeliver(const QString &key, const TileCoord &coord, int pixelSize);
    void deliverTile(const QString &key, const QImage &image, const QString &error);

    QString m_tilesRoot;
    bool m_offline = false;
    std::atomic<bool> m_tilesEnabled{true};
    std::atomic<bool> m_stopping{false};

    std::unique_ptr<Basemap> m_basemap;

    mutable QMutex m_mutex;
    QString m_customUrlTemplate;
    qint64 m_memCacheBudget = kDefaultMemCacheBytes;
    QCache<QString, QImage> m_memCache;
    // Responses that are alive: each one detaches itself before it is destroyed.
    QHash<QString, QList<MapTileResponse *>> m_waiters;
    QSet<QString> m_inFlightNet;

    QThreadPool m_diskPool;
    QThread *m_netThread = nullptr;
    QObject *m_netWorker = nullptr;
    QNetworkAccessManager *m_nam = nullptr;
};

} // namespace chitra
