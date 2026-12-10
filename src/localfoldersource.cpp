#include "localfoldersource.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QMutexLocker>
#include <QRunnable>
#include <QSet>
#include <QTimeZone>

#include <functional>
#include <optional>

#include "cachemanager.h"
#include "catalogdb.h"

namespace chitra {

namespace {

class LambdaTask : public QRunnable {
public:
    explicit LambdaTask(std::function<void()> fn) : m_fn(std::move(fn)) { setAutoDelete(true); }
    void run() override { m_fn(); }
private:
    std::function<void()> m_fn;
};

int epochMsToLocalDay(qint64 epochMs, int *tzOffsetOut = nullptr) {
    const QDateTime dt = QDateTime::fromMSecsSinceEpoch(epochMs, QTimeZone::LocalTime);
    if (tzOffsetOut)
        *tzOffsetOut = dt.offsetFromUtc();
    const QDate d = dt.date();
    return d.year() * 10000 + d.month() * 100 + d.day();
}

std::optional<qint64> parseExifDateTimeMs(const QImageReader &reader) {
    static const QStringList kDateKeys = {
        QStringLiteral("DateTimeOriginal"),
        QStringLiteral("Exif.Photo.DateTimeOriginal"),
        QStringLiteral("EXIF:DateTimeOriginal"),
        QStringLiteral("DateTimeDigitized"),
        QStringLiteral("DateTime"),
        QStringLiteral("Creation Time"),
    };
    for (const QString &key : kDateKeys) {
        const QString raw = reader.text(key).trimmed();
        if (raw.isEmpty())
            continue;
        QDateTime dt = QDateTime::fromString(raw.left(19), QStringLiteral("yyyy:MM:dd HH:mm:ss"));
        if (!dt.isValid())
            dt = QDateTime::fromString(raw, Qt::ISODate);
        if (!dt.isValid())
            dt = QDateTime::fromString(raw.left(19), QStringLiteral("yyyy-MM-dd HH:mm:ss"));
        if (dt.isValid()) {
            if (dt.timeSpec() == Qt::LocalTime)
                dt.setTimeZone(QTimeZone::LocalTime);
            return dt.toMSecsSinceEpoch();
        }
    }
    return std::nullopt;
}

constexpr int kMaxFailedThumbCacheEntries = 4096;

} // namespace

QString LocalFolderSource::makeSourceId(const QString &rootPath) {
    const QString canonical = QDir::cleanPath(QFileInfo(rootPath).absoluteFilePath());
    const QByteArray hash = QCryptographicHash::hash(canonical.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QStringLiteral("local:") + QString::fromLatin1(hash.left(12));
}

bool LocalFolderSource::isSupportedMediaFile(const QString &filePath, bool *isVideoOut) {
    const QString ext = QFileInfo(filePath).suffix().toLower();
    static const QSet<QString> kImageExts = {
        QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
        QStringLiteral("heic"), QStringLiteral("heif"), QStringLiteral("webp"),
        QStringLiteral("avif"), QStringLiteral("gif"), QStringLiteral("bmp"),
        QStringLiteral("tif"), QStringLiteral("tiff"), QStringLiteral("jxl"),
        QStringLiteral("dng"), QStringLiteral("cr2"), QStringLiteral("cr3"),
        QStringLiteral("nef"), QStringLiteral("arw"), QStringLiteral("raf"),
        QStringLiteral("orf"), QStringLiteral("rw2"),
    };
    static const QSet<QString> kVideoExts = {
        QStringLiteral("mov"), QStringLiteral("mp4"), QStringLiteral("m4v"),
        QStringLiteral("mkv"), QStringLiteral("webm"),
    };
    if (kImageExts.contains(ext)) {
        if (isVideoOut) *isVideoOut = false;
        return true;
    }
    if (kVideoExts.contains(ext)) {
        if (isVideoOut) *isVideoOut = true;
        return true;
    }
    return false;
}

LocalFolderSource::LocalFolderSource(CatalogDb *db, CacheManager *cache,
                                     const QString &rootPath, QObject *parent)
    : PhotoSource(parent),
      m_db(db),
      m_cache(cache),
      m_rootPath(QDir::cleanPath(QFileInfo(rootPath).absoluteFilePath())),
      m_sourceId(makeSourceId(m_rootPath)),
      m_displayName(QFileInfo(m_rootPath).fileName().isEmpty() ? m_rootPath : QFileInfo(m_rootPath).fileName()) {
    m_pool.setMaxThreadCount(2);

    if (m_db) {
        SourceInfo info;
        info.sourceId = m_sourceId;
        info.kind = QStringLiteral("local");
        info.label = m_displayName;
        info.configJson = QString::fromUtf8(
            QJsonDocument(QJsonObject{{QStringLiteral("rootPath"), m_rootPath}}).toJson(QJsonDocument::Compact));
        m_db->upsertSource(info);
    }

    m_rescanDebounce.setSingleShot(true);
    m_rescanDebounce.setInterval(300);
    connect(&m_rescanDebounce, &QTimer::timeout, this, &LocalFolderSource::refresh);

    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString &) {
        m_rescanDebounce.start();
    });
}

LocalFolderSource::~LocalFolderSource() {
    m_rescanDebounce.stop();
    m_cancelled.storeRelease(1);
    m_pool.clear();
    m_pool.waitForDone();
}

void LocalFolderSource::refresh() {
    if (!m_db || m_rootPath.isEmpty() || m_cancelled.loadAcquire())
        return;
    if (!m_scanning.testAndSetOrdered(0, 1)) {
        m_rescanPending.storeRelease(1);
        if (m_scanning.testAndSetOrdered(0, 1)) {
            m_rescanPending.storeRelease(0);
            m_pool.start(new LambdaTask([this] { runScan(); }));
        }
        return;
    }

    m_rescanPending.storeRelease(0);
    m_pool.start(new LambdaTask([this] { runScan(); }));
}

void LocalFolderSource::runScan() {
    QVector<LightAsset> found;
    QStringList watchedDirs;

    const QDir rootDir(m_rootPath);
    if (!rootDir.exists()) {
        m_scanning.fetchAndStoreOrdered(0);
        QMetaObject::invokeMethod(this, [this] {
            emit errorOccurred(tr("Folder not found: %1").arg(m_rootPath));
        }, Qt::QueuedConnection);
        if (!m_cancelled.loadAcquire() && m_rescanPending.testAndSetOrdered(1, 0)) {
            QMetaObject::invokeMethod(this, [this] {
                if (!m_cancelled.loadAcquire())
                    refresh();
            }, Qt::QueuedConnection);
        }
        return;
    }

    QMetaObject::invokeMethod(this, [this] {
        if (!m_cancelled.loadAcquire())
            emit syncProgress(m_sourceId, 0, 0, QStringLiteral("scanning"));
    }, Qt::QueuedConnection);

    QHash<QString, ScannedMeta> prevCache;
    {
        QMutexLocker lock(&m_scanCacheMutex);
        prevCache = m_scanCache;
    }
    QHash<QString, ScannedMeta> nextCache;
    nextCache.reserve(prevCache.size());

    watchedDirs << m_rootPath;
    QDirIterator it(m_rootPath, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

    while (it.hasNext() && !m_cancelled.loadAcquire()) {
        const QString path = it.next();
        const QFileInfo fi = it.fileInfo();
        if (fi.isDir()) {
            if (!fi.fileName().startsWith(QLatin1Char('.')) && watchedDirs.size() < 256)
                watchedDirs << path;
            continue;
        }
        if (fi.fileName().startsWith(QLatin1Char('.')))
            continue;

        bool isVideo = false;
        if (!isSupportedMediaFile(path, &isVideo))
            continue;

        const QString relPath = rootDir.relativeFilePath(path);
        const QString assetId = QString::fromLatin1(
            QCryptographicHash::hash(relPath.toUtf8(), QCryptographicHash::Sha256).toHex().left(32));
        const qint64 mtimeMs = fi.lastModified().toMSecsSinceEpoch();
        const qint64 fileSize = fi.size();

        ScannedMeta meta;
        const auto cachedIt = prevCache.constFind(relPath);
        if (cachedIt != prevCache.constEnd()
            && cachedIt->mtimeMs == mtimeMs
            && cachedIt->size == fileSize) {
            meta = *cachedIt;
        } else {
            meta.mtimeMs = mtimeMs;
            meta.size = fileSize;
            meta.captureEpochMs = mtimeMs;
            if (!isVideo) {
                QImageReader reader(path);
                reader.setAutoTransform(true);
                QSize sz = reader.size();
                if (sz.isValid()) {
                    if (reader.transformation() & QImageIOHandler::TransformationRotate90)
                        sz.transpose();
                    meta.width = sz.width();
                    meta.height = sz.height();
                }
                if (const auto exifMs = parseExifDateTimeMs(reader); exifMs.has_value())
                    meta.captureEpochMs = *exifMs;
            }
        }
        nextCache.insert(relPath, meta);

        LightAsset item;
        item.sourceId = m_sourceId;
        item.assetId = assetId;
        item.zoneName = QStringLiteral("local");
        item.filename = fi.fileName();
        item.localPath = path;
        item.captureEpochMs = meta.captureEpochMs;
        item.addedEpochMs = nowMs;
        item.localDay = epochMsToLocalDay(item.captureEpochMs, &item.tzOffsetSec);
        item.width = meta.width;
        item.height = meta.height;
        item.flags = FlagLocal | (isVideo ? FlagVideo : FlagNone);

        // Cache key mixes path hash + mtime + size so edited files invalidate thumbnails automatically.
        const QString thumbKey = QStringLiteral("%1:%2:%3").arg(assetId).arg(mtimeMs).arg(fileSize);
        item.thumbChecksum = thumbKey;
        item.originalChecksum = thumbKey;

        found.push_back(std::move(item));
    }

    if (!m_cancelled.loadAcquire()) {
        {
            QMutexLocker lock(&m_scanCacheMutex);
            m_scanCache = std::move(nextCache);
        }
        m_db->syncLocalAssets(m_sourceId, found);
        const int count = found.size();
        QMetaObject::invokeMethod(this, [this, watchedDirs, count] {
            watchDirectories(watchedDirs);
            emit syncProgress(m_sourceId, count, count, QStringLiteral("idle"));
            emit catalogChanged();
        }, Qt::QueuedConnection);
    }

    m_scanning.fetchAndStoreOrdered(0);
    if (!m_cancelled.loadAcquire() && m_rescanPending.testAndSetOrdered(1, 0)) {
        QMetaObject::invokeMethod(this, [this] {
            if (!m_cancelled.loadAcquire())
                refresh();
        }, Qt::QueuedConnection);
    }
}

void LocalFolderSource::watchDirectories(const QStringList &dirs) {
    const QStringList existingList = m_watcher.directories();
    const QSet<QString> existingSet(existingList.cbegin(), existingList.cend());
    const QSet<QString> targetSet(dirs.cbegin(), dirs.cend());

    QStringList toRemove;
    for (const QString &d : existingSet) {
        if (!targetSet.contains(d))
            toRemove << d;
    }
    QStringList toAdd;
    for (const QString &d : targetSet) {
        if (!existingSet.contains(d))
            toAdd << d;
    }

    if (!toRemove.isEmpty())
        m_watcher.removePaths(toRemove);
    if (!toAdd.isEmpty())
        m_watcher.addPaths(toAdd);
}

void LocalFolderSource::requestAsset(const QString &assetId, CacheTier tier, bool highPriority) {
    if (!m_db || !m_cache || m_cancelled.loadAcquire())
        return;

    const auto assetOpt = m_db->getAsset(m_sourceId, assetId);
    if (!assetOpt || assetOpt->localPath.isEmpty())
        return;

    const LightAsset asset = *assetOpt;
    if (tier == CacheTier::Video) {
        if (asset.isVideo()) {
            emit assetReady(m_sourceId, assetId, tier, asset.localPath);
            return;
        }
        if (asset.isLivePhoto()) {
            const QFileInfo fi(asset.localPath);
            const QString stem = fi.dir().filePath(fi.completeBaseName());
            static const QStringList kCompanionExts = {
                QStringLiteral(".mov"), QStringLiteral(".MOV"),
                QStringLiteral(".mp4"), QStringLiteral(".MP4"),
            };
            for (const QString &ext : kCompanionExts) {
                const QString candidate = stem + ext;
                if (QFileInfo::exists(candidate)) {
                    emit assetReady(m_sourceId, assetId, tier, candidate);
                    return;
                }
            }
        }
        emit assetFailed(m_sourceId, assetId, tier, QStringLiteral("No playable video clip for local asset"));
        return;
    }
    if (tier == CacheTier::Original || tier == CacheTier::Display) {
        emit assetReady(m_sourceId, assetId, tier, asset.localPath);
        return;
    }

    if (asset.isVideo())
        return;

    const QString thumbKey = asset.thumbChecksum.isEmpty() ? asset.compositeKey() : asset.thumbChecksum;
    if (const QString cached = m_cache->lookupPath(thumbKey, CacheTier::Thumb, false); !cached.isEmpty()) {
        emit assetReady(m_sourceId, assetId, CacheTier::Thumb, cached);
        return;
    }

    {
        QMutexLocker lock(&m_requestMutex);
        if (m_failedThumbKeys.contains(thumbKey)) {
            lock.unlock();
            emit assetFailed(m_sourceId, assetId, CacheTier::Thumb, QStringLiteral("Failed to decode local image"));
            return;
        }
        if (m_inFlightAssets.contains(assetId)) {
            m_cancelledAssets.remove(assetId);
            return;
        }
        m_inFlightAssets.insert(assetId);
        m_cancelledAssets.remove(assetId);
    }

    m_pool.start(new LambdaTask([this, assetId, thumbKey, localPath = asset.localPath] {
        if (m_cancelled.loadAcquire()) {
            QMutexLocker lock(&m_requestMutex);
            m_inFlightAssets.remove(assetId);
            m_cancelledAssets.remove(assetId);
            return;
        }
        {
            QMutexLocker lock(&m_requestMutex);
            if (m_cancelledAssets.remove(assetId)) {
                m_inFlightAssets.remove(assetId);
                return;
            }
        }

        const QString path = m_cache->ensureLocalThumbnail(thumbKey, localPath);

        bool wasCancelled = false;
        {
            QMutexLocker lock(&m_requestMutex);
            m_inFlightAssets.remove(assetId);
            wasCancelled = m_cancelledAssets.remove(assetId);
            if (path.isEmpty() && !wasCancelled && !m_cancelled.loadAcquire()) {
                if (m_failedThumbKeys.size() >= kMaxFailedThumbCacheEntries)
                    m_failedThumbKeys.clear();
                m_failedThumbKeys.insert(thumbKey);
            }
        }

        if (wasCancelled || m_cancelled.loadAcquire())
            return;

        if (!path.isEmpty()) {
            QMetaObject::invokeMethod(this, [this, assetId, path] {
                emit assetReady(m_sourceId, assetId, CacheTier::Thumb, path);
            }, Qt::QueuedConnection);
        } else {
            QMetaObject::invokeMethod(this, [this, assetId] {
                emit assetFailed(m_sourceId, assetId, CacheTier::Thumb, QStringLiteral("Failed to decode local image"));
            }, Qt::QueuedConnection);
        }
    }), highPriority ? 1 : 0);
}

void LocalFolderSource::cancelAssetRequests(const QStringList &assetIds, CacheTier tier) {
    if (tier != CacheTier::Thumb || assetIds.isEmpty())
        return;
    QMutexLocker lock(&m_requestMutex);
    for (const QString &assetId : assetIds) {
        if (m_inFlightAssets.contains(assetId))
            m_cancelledAssets.insert(assetId);
    }
}

} // namespace chitra
