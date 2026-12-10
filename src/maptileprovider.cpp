#include "maptileprovider.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QUrl>

namespace chitra {

namespace {

constexpr int kMinTileZoom = 0;
constexpr int kMaxTileZoom = 19;

QImage transparentTile() {
    QImage img(1, 1, QImage::Format_RGBA8888);
    img.fill(Qt::transparent);
    return img;
}

} // namespace

MapTileResponse::MapTileResponse(MapTileProvider *provider, QString key)
    : m_provider(provider), m_key(std::move(key)) {}

MapTileResponse::~MapTileResponse() {
    if (m_provider && !m_finished.load())
        m_provider->detachWaiter(m_key, this);
}

QQuickTextureFactory *MapTileResponse::textureFactory() const {
    if (m_image.isNull())
        return nullptr;
    return QQuickTextureFactory::textureFactoryForImage(m_image);
}

void MapTileResponse::cancel() {
    if (m_cancelled.exchange(true))
        return;
    if (m_provider)
        m_provider->detachWaiter(m_key, this);
    if (!m_finished.exchange(true))
        emit finished();
}

void MapTileResponse::finishWithImage(QImage image) {
    if (m_cancelled.load() || m_finished.exchange(true))
        return;
    m_image = std::move(image);
    emit finished();
}

void MapTileResponse::finishEmpty(const QString &error) {
    if (m_cancelled.load() || m_finished.exchange(true))
        return;
    m_error = error;
    m_image = transparentTile();
    emit finished();
}

MapTileProvider::MapTileProvider(const QString &cacheRoot, bool offline, const QString &customUrlTemplate)
    : m_tilesRoot(QDir(cacheRoot).filePath(QStringLiteral("maptiles"))),
      m_offline(offline),
      m_customUrlTemplate(customUrlTemplate.trimmed()),
      m_memCache(kMemCacheBytes) {
    m_diskPool.setMaxThreadCount(2);
    if (m_offline)
        m_tilesEnabled.store(false);
}

MapTileProvider::~MapTileProvider() {
    m_stopping.store(true);
    m_diskPool.waitForDone();
    if (m_netThread) {
        if (m_netWorker) {
            QMetaObject::invokeMethod(
                m_netWorker,
                [this] {
                    delete m_nam;
                    m_nam = nullptr;
                    delete m_netWorker;
                    m_netWorker = nullptr;
                },
                Qt::BlockingQueuedConnection);
        }
        m_netThread->quit();
        m_netThread->wait();
        delete m_netThread;
        m_netThread = nullptr;
    }
}

void MapTileProvider::setTilesEnabled(bool enabled) {
    m_tilesEnabled.store(!m_offline && enabled);
}

void MapTileProvider::setCustomUrlTemplate(const QString &urlTemplate) {
    QMutexLocker locker(&m_mutex);
    m_customUrlTemplate = urlTemplate.trimmed();
}

QString MapTileProvider::customUrlTemplate() const {
    QMutexLocker locker(&m_mutex);
    return m_customUrlTemplate;
}

void MapTileProvider::clearMemoryCache() {
    QMutexLocker locker(&m_mutex);
    m_memCache.clear();
}

MapTileProvider::TileCoord MapTileProvider::parseTileId(const QString &id) {
    TileCoord out;
    const QString clean = id.section(QLatin1Char('?'), 0, 0);
    const QStringList parts = clean.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.size() != 4)
        return out;
    const QString style = parts.at(0);
    if (style != QLatin1String("light") && style != QLatin1String("dark"))
        return out;
    bool okZ = false, okX = false, okY = false;
    const int z = parts.at(1).toInt(&okZ);
    const int x = parts.at(2).toInt(&okX);
    const int y = parts.at(3).toInt(&okY);
    if (!okZ || !okX || !okY || z < kMinTileZoom || z > kMaxTileZoom)
        return out;
    const int maxCoord = 1 << z;
    if (x < 0 || x >= maxCoord || y < 0 || y >= maxCoord)
        return out;
    out.style = style;
    out.z = z;
    out.x = x;
    out.y = y;
    out.valid = true;
    return out;
}

QString MapTileProvider::tileDiskPath(const QString &style, int z, int x, int y) const {
    return QDir(m_tilesRoot)
        .filePath(QStringLiteral("%1/%2/%3/%4.png").arg(style).arg(z).arg(x).arg(y));
}

QString MapTileProvider::tileUrl(const QString &style, int z, int x, int y) const {
    QString tpl;
    {
        QMutexLocker locker(&m_mutex);
        tpl = m_customUrlTemplate;
    }
    if (tpl.isEmpty()) {
        if (style == QLatin1String("dark"))
            tpl = QStringLiteral("https://basemaps.cartocdn.com/dark_all/{z}/{x}/{y}.png");
        else
            tpl = QStringLiteral("https://basemaps.cartocdn.com/rastertiles/voyager/{z}/{x}/{y}.png");
    }
    tpl.replace(QStringLiteral("{z}"), QString::number(z));
    tpl.replace(QStringLiteral("{x}"), QString::number(x));
    tpl.replace(QStringLiteral("{y}"), QString::number(y));
    tpl.replace(QStringLiteral("{style}"), style);
    return tpl;
}

QQuickImageResponse *MapTileProvider::requestImageResponse(const QString &id, const QSize &) {
    const TileCoord coord = parseTileId(id);
    const QString key = coord.valid
        ? QStringLiteral("%1/%2/%3/%4").arg(coord.style).arg(coord.z).arg(coord.x).arg(coord.y)
        : id;
    auto *resp = new MapTileResponse(this, key);

    if (!coord.valid || m_stopping.load()) {
        QMetaObject::invokeMethod(resp, [resp] { resp->finishEmpty(); }, Qt::QueuedConnection);
        return resp;
    }

    {
        QMutexLocker locker(&m_mutex);
        if (const QImage *cached = m_memCache.object(key)) {
            QImage copy = *cached;
            locker.unlock();
            QMetaObject::invokeMethod(
                resp, [resp, img = std::move(copy)]() mutable { resp->finishWithImage(std::move(img)); },
                Qt::QueuedConnection);
            return resp;
        }
        auto &waiters = m_waiters[key];
        const bool alreadyPending = !waiters.isEmpty();
        waiters.append(QPointer<MapTileResponse>(resp));
        if (alreadyPending)
            return resp;
    }

    const QString diskPath = tileDiskPath(coord.style, coord.z, coord.x, coord.y);
    m_diskPool.start([this, key, coord, diskPath] {
        if (m_stopping.load()) {
            deliverTile(key, QImage(), QString());
            return;
        }
        if (QFileInfo::exists(diskPath)) {
            QImage img;
            if (img.load(diskPath) && !img.isNull()) {
                deliverTile(key, img, QString());
                return;
            }
        }
        if (!m_tilesEnabled.load() || m_offline) {
            deliverTile(key, QImage(), QString());
            return;
        }
        startNetworkFetch(key, coord);
    });

    return resp;
}

void MapTileProvider::detachWaiter(const QString &key, MapTileResponse *response) {
    QMutexLocker locker(&m_mutex);
    auto it = m_waiters.find(key);
    if (it == m_waiters.end())
        return;
    it->removeAll(QPointer<MapTileResponse>(response));
    if (it->isEmpty())
        m_waiters.erase(it);
}

void MapTileProvider::ensureNetworkWorker() {
    QMutexLocker locker(&m_mutex);
    if (m_netThread)
        return;
    m_netThread = new QThread();
    m_netThread->setObjectName(QStringLiteral("chitra-maptiles"));
    m_netWorker = new QObject();
    m_netWorker->moveToThread(m_netThread);
    m_netThread->start();
}

void MapTileProvider::startNetworkFetch(const QString &key, const TileCoord &coord) {
    {
        QMutexLocker locker(&m_mutex);
        if (m_stopping.load() || m_waiters.value(key).isEmpty()) {
            return;
        }
        if (m_inFlightNet.contains(key))
            return;
        m_inFlightNet.insert(key);
    }

    ensureNetworkWorker();
    const QString urlStr = tileUrl(coord.style, coord.z, coord.x, coord.y);
    const QString diskPath = tileDiskPath(coord.style, coord.z, coord.x, coord.y);

    QMetaObject::invokeMethod(
        m_netWorker,
        [this, key, urlStr, diskPath] {
            if (m_stopping.load()) {
                deliverTile(key, QImage(), QString());
                return;
            }
            if (!m_nam)
                m_nam = new QNetworkAccessManager(m_netWorker);

            QNetworkRequest req{QUrl(urlStr)};
            req.setTransferTimeout(12000);
            req.setHeader(QNetworkRequest::UserAgentHeader,
                          QStringLiteral("Chitra/%1 (+https://github.com/chitra)").arg(QStringLiteral(CHITRA_VERSION)));
            req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::NoLessSafeRedirectPolicy);

            QNetworkReply *reply = m_nam->get(req);
            QObject::connect(reply, &QNetworkReply::finished, m_netWorker, [this, reply, key, diskPath] {
                reply->deleteLater();
                const QByteArray body = (reply->error() == QNetworkReply::NoError) ? reply->readAll() : QByteArray();
                const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

                if (m_stopping.load() || body.isEmpty() || status >= 400) {
                    deliverTile(key, QImage(), QString());
                    return;
                }

                // Decode and write to disk off the network thread so downloads stay snappy.
                m_diskPool.start([this, key, body, diskPath] {
                    QImage img;
                    if (!img.loadFromData(body) || img.isNull()) {
                        deliverTile(key, QImage(), QString());
                        return;
                    }
                    const QFileInfo fi(diskPath);
                    QDir().mkpath(fi.absolutePath());
                    QSaveFile out(diskPath);
                    if (out.open(QIODevice::WriteOnly)) {
                        out.write(body);
                        out.commit();
                    }
                    deliverTile(key, img, QString());
                });
            });
        },
        Qt::QueuedConnection);
}

void MapTileProvider::deliverTile(const QString &key, const QImage &image, const QString &error) {
    QList<QPointer<MapTileResponse>> targets;
    {
        QMutexLocker locker(&m_mutex);
        m_inFlightNet.remove(key);
        if (!image.isNull()) {
            const qint64 cost = qMax<qint64>(1, image.sizeInBytes());
            m_memCache.insert(key, new QImage(image), int(qMin<qint64>(cost, kMemCacheBytes)));
        }
        targets = m_waiters.take(key);
    }

    for (const QPointer<MapTileResponse> &ptr : targets) {
        if (!ptr)
            continue;
        QMetaObject::invokeMethod(
            ptr.data(),
            [ptr, image, error] {
                if (!ptr)
                    return;
                if (!image.isNull())
                    ptr->finishWithImage(image);
                else
                    ptr->finishEmpty(error);
            },
            Qt::QueuedConnection);
    }
}

} // namespace chitra
