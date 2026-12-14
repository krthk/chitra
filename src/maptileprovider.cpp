#include "maptileprovider.h"

#include "basemap.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QUrl>

#include <algorithm>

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

MapTileProvider::MapTileProvider(const QString &cacheRoot,
                                 bool offline,
                                 const QString &customUrlTemplate,
                                 const QString &basemapPath)
    : m_tilesRoot(QDir(cacheRoot).filePath(QStringLiteral("maptiles"))),
      m_offline(offline),
      m_basemap(std::make_unique<Basemap>(basemapPath)),
      m_customUrlTemplate(customUrlTemplate.trimmed()),
      m_memCache(kDefaultMemCacheBytes) {
    m_diskPool.setMaxThreadCount(std::clamp(QThread::idealThreadCount() / 2, 2, 4));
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
    const bool next = !m_offline && enabled;
    const bool prev = m_tilesEnabled.exchange(next);
    if (prev != next) {
        QMutexLocker locker(&m_mutex);
        m_memCache.clear();
    }
}

void MapTileProvider::setCustomUrlTemplate(const QString &urlTemplate) {
    QMutexLocker locker(&m_mutex);
    const QString trimmed = urlTemplate.trimmed();
    if (m_customUrlTemplate == trimmed)
        return;
    m_customUrlTemplate = trimmed;
    m_memCache.clear();
}

QString MapTileProvider::customUrlTemplate() const {
    QMutexLocker locker(&m_mutex);
    return m_customUrlTemplate;
}

bool MapTileProvider::hasCustomUrlTemplate() const {
    QMutexLocker locker(&m_mutex);
    return !m_customUrlTemplate.isEmpty();
}

void MapTileProvider::setViewportPixels(int widthPx, int heightPx) {
    if (widthPx <= 0 || heightPx <= 0)
        return;
    const qint64 w = std::min(widthPx, 8192);
    const qint64 h = std::min(heightPx, 8192);
    // Budget for ~3 full physical viewports of decoded tiles (4 bytes/px).
    const qint64 wanted = w * h * 4LL * 3LL;
    const qint64 budget = std::clamp(wanted, kMinMemCacheBytes, kMaxMemCacheBytes);
    QMutexLocker locker(&m_mutex);
    if (m_memCacheBudget != budget) {
        m_memCacheBudget = budget;
        m_memCache.setMaxCost(int(budget));
    }
}

void MapTileProvider::clearMemoryCache() {
    {
        QMutexLocker locker(&m_mutex);
        m_memCache.clear();
    }
    if (m_basemap)
        m_basemap->unload();
}

int MapTileProvider::snapTilePixels(const QSize &requestedSize) {
    const int req = std::max(requestedSize.width(), requestedSize.height());
    if (req <= 0)
        return Basemap::kDefaultTilePixels;
    if (req <= 288)
        return 256;
    if (req <= 448)
        return 384;
    if (req <= 640)
        return 512;
    if (req <= 896)
        return 768;
    return 1024;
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

QString MapTileProvider::customUrlNamespace(const QString &urlTemplate) {
    const QByteArray hash = QCryptographicHash::hash(urlTemplate.toUtf8(), QCryptographicHash::Sha256);
    return QString::fromLatin1(hash.toHex().left(12));
}

QString MapTileProvider::tileDiskPath(const QString &style, int z, int x, int y) const {
    QString tpl;
    {
        QMutexLocker locker(&m_mutex);
        tpl = m_customUrlTemplate;
    }
    if (tpl.isEmpty())
        return QString();
    const QString ns = customUrlNamespace(tpl);
    return QDir(m_tilesRoot)
        .filePath(QStringLiteral("%1/%2/%3/%4/%5.png").arg(ns, style).arg(z).arg(x).arg(y));
}

QString MapTileProvider::tileUrl(const QString &style, int z, int x, int y) const {
    QString tpl;
    {
        QMutexLocker locker(&m_mutex);
        tpl = m_customUrlTemplate;
    }
    if (tpl.isEmpty())
        return QString();
    tpl.replace(QStringLiteral("{z}"), QString::number(z));
    tpl.replace(QStringLiteral("{x}"), QString::number(x));
    tpl.replace(QStringLiteral("{y}"), QString::number(y));
    tpl.replace(QStringLiteral("{style}"), style);
    return tpl;
}

QQuickImageResponse *MapTileProvider::requestImageResponse(const QString &id, const QSize &requestedSize) {
    const TileCoord coord = parseTileId(id);
    const int pixelSize = snapTilePixels(requestedSize);

    QString customUrl;
    {
        QMutexLocker locker(&m_mutex);
        customUrl = m_customUrlTemplate;
    }
    const bool useCustom = !customUrl.isEmpty() && m_tilesEnabled.load();
    const QString modePrefix = useCustom
        ? (QStringLiteral("c:") + customUrlNamespace(customUrl) + QLatin1Char(':'))
        : QStringLiteral("b:%1:").arg(pixelSize);
    const QString key = coord.valid
        ? (modePrefix + QStringLiteral("%1/%2/%3/%4").arg(coord.style).arg(coord.z).arg(coord.x).arg(coord.y))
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
        waiters.append(resp);
        if (alreadyPending)
            return resp;
    }

    const QString diskPath = useCustom ? tileDiskPath(coord.style, coord.z, coord.x, coord.y) : QString();
    const QString urlStr = useCustom ? tileUrl(coord.style, coord.z, coord.x, coord.y) : QString();

    m_diskPool.start([this, key, coord, pixelSize, useCustom, diskPath, urlStr] {
        if (m_stopping.load()) {
            deliverTile(key, QImage(), QString());
            return;
        }
        if (useCustom && !diskPath.isEmpty() && QFileInfo::exists(diskPath)) {
            QImage img;
            if (img.load(diskPath) && !img.isNull()) {
                deliverTile(key, img, QString());
                return;
            }
        }
        if (useCustom && !m_offline && !urlStr.isEmpty()) {
            startNetworkFetch(key, coord, pixelSize, urlStr, diskPath);
            return;
        }
        renderOfflineAndDeliver(key, coord, pixelSize);
    });

    return resp;
}

void MapTileProvider::renderOfflineAndDeliver(const QString &key, const TileCoord &coord, int pixelSize) {
    {
        QMutexLocker locker(&m_mutex);
        if (m_stopping.load() || m_waiters.value(key).isEmpty()) {
            m_inFlightNet.remove(key);
            return;
        }
    }
    QImage rendered;
    if (m_basemap)
        rendered = m_basemap->renderTile(coord.style, coord.z, coord.x, coord.y, pixelSize);
    deliverTile(key, rendered, QString());
}

void MapTileProvider::detachWaiter(const QString &key, MapTileResponse *response) {
    QMutexLocker locker(&m_mutex);
    auto it = m_waiters.find(key);
    if (it == m_waiters.end())
        return;
    it->removeAll(response);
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

void MapTileProvider::startNetworkFetch(const QString &key, const TileCoord &coord, int pixelSize,
                                        const QString &urlStr, const QString &diskPath) {
    {
        QMutexLocker locker(&m_mutex);
        if (m_stopping.load() || m_waiters.value(key).isEmpty())
            return;
        if (m_inFlightNet.contains(key))
            return;
        m_inFlightNet.insert(key);
    }

    ensureNetworkWorker();

    QMetaObject::invokeMethod(
        m_netWorker,
        [this, key, coord, pixelSize, urlStr, diskPath] {
            if (m_stopping.load()) {
                deliverTile(key, QImage(), QString());
                return;
            }
            const QUrl tileUrlObj(urlStr);
            const QString scheme = tileUrlObj.scheme().toLower();
            if (!tileUrlObj.isValid() || (scheme != QLatin1String("https") && scheme != QLatin1String("http"))) {
                m_diskPool.start([this, key, coord, pixelSize] {
                    renderOfflineAndDeliver(key, coord, pixelSize);
                });
                return;
            }
            if (!m_nam)
                m_nam = new QNetworkAccessManager(m_netWorker);

            QNetworkRequest req{tileUrlObj};
            req.setTransferTimeout(12000);
            req.setHeader(QNetworkRequest::UserAgentHeader,
                          QStringLiteral("Chitra/%1 (+https://github.com/krthk/chitra)").arg(QStringLiteral(CHITRA_VERSION)));
            req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::NoLessSafeRedirectPolicy);

            QNetworkReply *reply = m_nam->get(req);
            static constexpr qint64 kMaxTileBytes = 8LL * 1024 * 1024;
            QObject::connect(reply, &QNetworkReply::downloadProgress, m_netWorker,
                             [reply](qint64 received, qint64 total) {
                if (received > kMaxTileBytes || total > kMaxTileBytes)
                    reply->abort();
            });
            QObject::connect(reply, &QNetworkReply::finished, m_netWorker,
                             [this, reply, key, coord, pixelSize, diskPath] {
                reply->deleteLater();
                const QByteArray body = (reply->error() == QNetworkReply::NoError && reply->bytesAvailable() <= kMaxTileBytes)
                                            ? reply->readAll()
                                            : QByteArray();
                const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

                if (m_stopping.load()) {
                    deliverTile(key, QImage(), QString());
                    return;
                }

                if (body.isEmpty() || body.size() > kMaxTileBytes || status >= 400) {
                    m_diskPool.start([this, key, coord, pixelSize] {
                        renderOfflineAndDeliver(key, coord, pixelSize);
                    });
                    return;
                }

                m_diskPool.start([this, key, coord, pixelSize, body, diskPath] {
                    QImage img;
                    if (!img.loadFromData(body) || img.isNull()) {
                        renderOfflineAndDeliver(key, coord, pixelSize);
                        return;
                    }
                    if (!diskPath.isEmpty()) {
                        const QFileInfo fi(diskPath);
                        QDir().mkpath(fi.absolutePath());
                        QSaveFile out(diskPath);
                        out.setDirectWriteFallback(false);
                        if (out.open(QIODevice::WriteOnly)) {
                            out.write(body);
                            out.commit();
                        }
                    }
                    deliverTile(key, img, QString());
                });
            });
        },
        Qt::QueuedConnection);
}

void MapTileProvider::deliverTile(const QString &key, const QImage &image, const QString &error) {
    // Post under the lock. The reader thread owns and deletes responses, and a waiting one
    // calls detachWaiter() first, so it can't be destroyed between the lookup and the post
    // (#115). Once posted, the event dies with its receiver.
    QMutexLocker locker(&m_mutex);
    m_inFlightNet.remove(key);
    if (!image.isNull()) {
        const qint64 cost = qMax<qint64>(1, image.sizeInBytes());
        m_memCache.insert(key, new QImage(image), int(qMin<qint64>(cost, m_memCacheBudget)));
    }
    const QList<MapTileResponse *> targets = m_waiters.take(key);
    for (MapTileResponse *resp : targets) {
        QMetaObject::invokeMethod(
            resp,
            [resp, image, error] {
                if (!image.isNull())
                    resp->finishWithImage(image);
                else
                    resp->finishEmpty(error);
            },
            Qt::QueuedConnection);
    }
}

} // namespace chitra
