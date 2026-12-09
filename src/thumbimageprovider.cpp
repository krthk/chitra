#include "thumbimageprovider.h"

#include <QAtomicInt>
#include <QFileInfo>
#include <QMetaObject>
#include <QPainter>
#include <QPointer>
#include <QRunnable>
#include <QThread>
#include <QUrl>

#include "cachemanager.h"
#include "catalogdb.h"

namespace chitra {

namespace {

constexpr int kMemCacheMaxBytes = 192 * 1024 * 1024; // 192 MiB

QImage makePlaceholder(const QSize &size, bool isVideo) {
    const int w = size.width() > 0 ? qMin(size.width(), 256) : 160;
    const int h = size.height() > 0 ? qMin(size.height(), 256) : 160;
    QImage img(w, h, QImage::Format_ARGB32_Premultiplied);
    img.fill(QColor(36, 38, 44));
    if (isVideo) {
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(255, 255, 255, 180));
        const int r = qMin(w, h) / 6;
        QPolygon tri;
        tri << QPoint(w / 2 - r / 2, h / 2 - r)
            << QPoint(w / 2 - r / 2, h / 2 + r)
            << QPoint(w / 2 + r, h / 2);
        p.drawPolygon(tri);
    }
    return img;
}

class AsyncPhotoResponse : public QQuickImageResponse {
    Q_OBJECT
public:
    AsyncPhotoResponse(const QString &sourceId, const QString &assetId,
                       CacheTier tier, const QSize &requestedSize,
                       ThumbImageProvider::CancelCallback cancelCb)
        : m_sourceId(sourceId),
          m_assetId(assetId),
          m_tier(tier),
          m_requestedSize(requestedSize),
          m_cancelCb(std::move(cancelCb)) {}

    QQuickTextureFactory *textureFactory() const override {
        return m_image.isNull() ? nullptr : QQuickTextureFactory::textureFactoryForImage(m_image);
    }

    void cancel() override {
        if (m_cancelled.testAndSetAcquire(0, 1)) {
            if (m_cancelCb)
                m_cancelCb(m_sourceId, m_assetId);
            emit finished();
        }
    }

    bool isCancelled() const { return m_cancelled.loadAcquire() != 0; }
    QSize requestedSize() const { return m_requestedSize; }
    CacheTier tier() const { return m_tier; }

    void deliver(QImage img) {
        if (m_cancelled.loadAcquire() != 0)
            return;
        m_image = std::move(img);
        emit finished();
    }

private:
    QString m_sourceId;
    QString m_assetId;
    CacheTier m_tier;
    QSize m_requestedSize;
    ThumbImageProvider::CancelCallback m_cancelCb;
    QAtomicInt m_cancelled{0};
    QImage m_image;
};

class DecodeRunnable : public QRunnable {
public:
    DecodeRunnable(QPointer<AsyncPhotoResponse> response,
                   QString path,
                   QSize targetSize,
                   QString memKey,
                   QMutex *memMutex,
                   QCache<QString, QImage> *memCache,
                   bool isVideo)
        : m_response(response),
          m_path(std::move(path)),
          m_targetSize(targetSize),
          m_memKey(std::move(memKey)),
          m_memMutex(memMutex),
          m_memCache(memCache),
          m_isVideo(isVideo) {
        setAutoDelete(true);
    }

    void run() override {
        if (!m_response || m_response->isCancelled())
            return;

        QImage img = CacheManager::decodeImage(m_path, m_targetSize);
        if (img.isNull())
            img = makePlaceholder(m_targetSize, m_isVideo);

        if (!m_response || m_response->isCancelled())
            return;

        if (!img.isNull() && m_memMutex && m_memCache) {
            const qint64 bytes = img.sizeInBytes();
            if (bytes > 0 && bytes < kMemCacheMaxBytes / 4) {
                QMutexLocker lock(m_memMutex);
                m_memCache->insert(m_memKey, new QImage(img), static_cast<int>(bytes));
            }
        }

        QMetaObject::invokeMethod(
            m_response,
            [resp = m_response, decoded = std::move(img)]() mutable {
                if (resp && !resp->isCancelled())
                    resp->deliver(std::move(decoded));
            },
            Qt::QueuedConnection);
    }

private:
    QPointer<AsyncPhotoResponse> m_response;
    QString m_path;
    QSize m_targetSize;
    QString m_memKey;
    QMutex *m_memMutex;
    QCache<QString, QImage> *m_memCache;
    bool m_isVideo = false;
};

} // namespace

ThumbImageProvider::ThumbImageProvider(CatalogDb *db, CacheManager *cache,
                                       FetchCallback fetchCb, CancelCallback cancelCb)
    : m_db(db),
      m_cache(cache),
      m_fetchCb(std::move(fetchCb)),
      m_cancelCb(std::move(cancelCb)),
      m_memCache(kMemCacheMaxBytes) {
    m_pool.setMaxThreadCount(qBound(2, QThread::idealThreadCount() / 2, 6));
}

ThumbImageProvider::~ThumbImageProvider() {
    m_pool.clear();
    m_pool.waitForDone();
}

void ThumbImageProvider::clearMemoryCache() {
    QMutexLocker lock(&m_memMutex);
    m_memCache.clear();
}

QString ThumbImageProvider::resolveDiskPath(const LightAsset &asset, CacheTier tier) const {
    if (!m_cache)
        return {};

    if (asset.isLocal()) {
        if (tier == CacheTier::Thumb) {
            const QString thumbKey = asset.thumbChecksum.isEmpty() ? asset.compositeKey() : asset.thumbChecksum;
            if (const QString p = m_cache->lookupPath(thumbKey, CacheTier::Thumb, false); !p.isEmpty())
                return p;
            return asset.isVideo() ? QString() : asset.localPath;
        }
        return asset.localPath;
    }

    // For iCloud assets, check checksum-keyed and assetId-keyed cache entries.
    const QString primaryKey = (tier == CacheTier::Thumb && !asset.thumbChecksum.isEmpty())
        ? asset.thumbChecksum
        : (tier == CacheTier::Display && !asset.editedChecksum.isEmpty())
            ? asset.editedChecksum
            : asset.compositeKey();

    if (const QString p = m_cache->lookupPath(primaryKey, tier, tier != CacheTier::Thumb); !p.isEmpty())
        return p;
    if (primaryKey != asset.compositeKey()) {
        if (const QString p = m_cache->lookupPath(asset.compositeKey(), tier, tier != CacheTier::Thumb); !p.isEmpty())
            return p;
    }
    // Display tier falls back gracefully to Original or Thumb if Display isn't cached yet.
    if (tier == CacheTier::Display) {
        if (const QString orig = m_cache->lookupPath(asset.compositeKey(), CacheTier::Original, true); !orig.isEmpty())
            return orig;
    }
    return {};
}

QQuickImageResponse *ThumbImageProvider::requestImageResponse(const QString &id, const QSize &requestedSize) {
    // Strip optional ?r=<rev> query string.
    const int qpos = id.indexOf(QLatin1Char('?'));
    const QString cleanId = qpos >= 0 ? id.left(qpos) : id;

    const int slash = cleanId.indexOf(QLatin1Char('/'));
    const QString tierStr = slash > 0 ? cleanId.left(slash) : QStringLiteral("thumb");
    const QString encodedKey = slash > 0 ? cleanId.mid(slash + 1) : cleanId;
    const QString key = QUrl::fromPercentEncoding(encodedKey.toUtf8());

    const int sep = key.indexOf(QLatin1Char('|'));
    const QString sourceId = sep > 0 ? key.left(sep) : QString();
    const QString assetId = sep > 0 ? key.mid(sep + 1) : key;

    const CacheTier tier = (tierStr == QLatin1String("display")) ? CacheTier::Display : CacheTier::Thumb;
    const QSize targetSize = requestedSize.isValid() && !requestedSize.isEmpty()
        ? requestedSize
        : (tier == CacheTier::Thumb ? QSize(360, 360) : QSize(2560, 2560));

    auto *response = new AsyncPhotoResponse(sourceId, assetId, tier, targetSize, m_cancelCb);

    const QString memKey = QStringLiteral("%1|%2|%3x%4")
        .arg(tierStr, key)
        .arg(targetSize.width())
        .arg(targetSize.height());

    {
        QMutexLocker lock(&m_memMutex);
        if (const QImage *hit = m_memCache.object(memKey)) {
            QImage copy = *hit;
            QMetaObject::invokeMethod(
                response,
                [resp = QPointer<AsyncPhotoResponse>(response), img = std::move(copy)]() mutable {
                    if (resp && !resp->isCancelled())
                        resp->deliver(std::move(img));
                },
                Qt::QueuedConnection);
            return response;
        }
    }

    const auto assetOpt = m_db ? m_db->getAsset(sourceId, assetId) : std::nullopt;
    if (!assetOpt) {
        QMetaObject::invokeMethod(
            response,
            [resp = QPointer<AsyncPhotoResponse>(response), targetSize]() {
                if (resp && !resp->isCancelled())
                    resp->deliver(makePlaceholder(targetSize, false));
            },
            Qt::QueuedConnection);
        return response;
    }

    const LightAsset asset = *assetOpt;
    const QString diskPath = resolveDiskPath(asset, tier);

    if (!diskPath.isEmpty() && QFileInfo::exists(diskPath)) {
        // For local images without a Tier 1 thumb yet, decode direct and also let LocalFolderSource cache it.
        if (asset.isLocal() && tier == CacheTier::Thumb && m_fetchCb && diskPath == asset.localPath)
            m_fetchCb(sourceId, assetId, CacheTier::Thumb, false);

        m_pool.start(
            new DecodeRunnable(response, diskPath, targetSize, memKey, &m_memMutex, &m_memCache, asset.isVideo()),
            tier == CacheTier::Display ? 2 : 0);
        return response;
    }

    if (asset.isLocal() && asset.isVideo()) {
        QMetaObject::invokeMethod(
            response,
            [resp = QPointer<AsyncPhotoResponse>(response), targetSize]() {
                if (resp && !resp->isCancelled())
                    resp->deliver(makePlaceholder(targetSize, true));
            },
            Qt::QueuedConnection);
        return response;
    }

    // Remote iCloud asset not yet cached on disk: register waiter and request download.
    const QString waitKey = cacheTierName(tier) + QLatin1Char('|') + key;
    {
        QMutexLocker lock(&m_waitMutex);
        m_waiters.insert(waitKey, response);
    }

    if (m_fetchCb)
        m_fetchCb(sourceId, assetId, tier, true);

    return response;
}

void ThumbImageProvider::onAssetReady(const QString &sourceId, const QString &assetId,
                                      CacheTier tier, const QString &localPath) {
    const QString key = sourceId + QLatin1Char('|') + assetId;
    const QString waitKey = cacheTierName(tier) + QLatin1Char('|') + key;

    QList<QPointer<QQuickImageResponse>> waiting;
    {
        QMutexLocker lock(&m_waitMutex);
        waiting = m_waiters.values(waitKey);
        m_waiters.remove(waitKey);
    }

    for (const QPointer<QQuickImageResponse> &ptr : waiting) {
        auto *resp = qobject_cast<AsyncPhotoResponse *>(ptr.data());
        if (!resp || resp->isCancelled())
            continue;
        const QString memKey = QStringLiteral("%1|%2|%3x%4")
            .arg(cacheTierName(tier), key)
            .arg(resp->requestedSize().width())
            .arg(resp->requestedSize().height());
        m_pool.start(
            new DecodeRunnable(resp, localPath, resp->requestedSize(), memKey, &m_memMutex, &m_memCache, false),
            tier == CacheTier::Display ? 2 : 1);
    }
}

} // namespace chitra

#include "thumbimageprovider.moc"
