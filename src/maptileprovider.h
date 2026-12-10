// Async Slippy Map tile provider with disk cache and lazy network worker.
//
// Zero startup cost: the network thread and QNetworkAccessManager are created lazily
// only when the user actually opens Map view and an uncached tile is requested.

#pragma once

#include <QCache>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QQuickAsyncImageProvider>
#include <QString>
#include <QThread>
#include <QThreadPool>

#include <atomic>

class QNetworkAccessManager;

namespace chitra {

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
    static constexpr qint64 kMemCacheBytes = 24LL * 1024LL * 1024LL; // ~96 decoded 256x256 tiles

    explicit MapTileProvider(const QString &cacheRoot,
                             bool offline = false,
                             const QString &customUrlTemplate = QString());
    ~MapTileProvider() override;

    void setTilesEnabled(bool enabled);
    bool tilesEnabled() const { return m_tilesEnabled.load(); }

    void setCustomUrlTemplate(const QString &urlTemplate);
    QString customUrlTemplate() const;

    void clearMemoryCache();

    QQuickImageResponse *requestImageResponse(const QString &id, const QSize &requestedSize) override;

    // Called by MapTileResponse on cancel/destruction.
    void detachWaiter(const QString &key, MapTileResponse *response);

    // Public for unit tests: computes the disk path for style/z/x/y.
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
    void ensureNetworkWorker();
    void startNetworkFetch(const QString &key, const TileCoord &coord);
    void deliverTile(const QString &key, const QImage &image, const QString &error);

    QString m_tilesRoot;
    bool m_offline = false;
    std::atomic<bool> m_tilesEnabled{true};
    std::atomic<bool> m_stopping{false};

    mutable QMutex m_mutex;
    QString m_customUrlTemplate;
    QCache<QString, QImage> m_memCache;
    QHash<QString, QList<QPointer<MapTileResponse>>> m_waiters;
    QSet<QString> m_inFlightNet;

    QThreadPool m_diskPool;
    QThread *m_netThread = nullptr;
    QObject *m_netWorker = nullptr;
    QNetworkAccessManager *m_nam = nullptr;
};

} // namespace chitra
