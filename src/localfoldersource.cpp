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
#include <QRunnable>
#include <QSet>
#include <QTimeZone>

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

    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString &) {
        refresh();
    });
}

LocalFolderSource::~LocalFolderSource() {
    m_cancelled.storeRelease(1);
    m_pool.clear();
    m_pool.waitForDone();
}

void LocalFolderSource::refresh() {
    if (!m_db || m_rootPath.isEmpty())
        return;
    if (!m_scanning.testAndSetAcquire(0, 1))
        return;

    m_pool.start(new LambdaTask([this] { runScan(); }));
}

void LocalFolderSource::runScan() {
    QVector<LightAsset> found;
    QStringList watchedDirs;

    const QDir rootDir(m_rootPath);
    if (!rootDir.exists()) {
        m_scanning.storeRelease(0);
        QMetaObject::invokeMethod(this, [this] {
            emit errorOccurred(tr("Folder not found: %1").arg(m_rootPath));
        }, Qt::QueuedConnection);
        return;
    }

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

        LightAsset item;
        item.sourceId = m_sourceId;
        item.assetId = assetId;
        item.zoneName = QStringLiteral("local");
        item.filename = fi.fileName();
        item.localPath = path;
        item.captureEpochMs = fi.lastModified().toMSecsSinceEpoch();
        item.addedEpochMs = nowMs;
        item.localDay = epochMsToLocalDay(item.captureEpochMs, &item.tzOffsetSec);
        item.flags = FlagLocal | (isVideo ? FlagVideo : FlagNone);

        // Cache key mixes path hash + mtime + size so edited files invalidate thumbnails automatically.
        const QString thumbKey = QStringLiteral("%1:%2:%3").arg(assetId).arg(item.captureEpochMs).arg(fi.size());
        item.thumbChecksum = thumbKey;
        item.originalChecksum = thumbKey;

        if (!isVideo) {
            QImageReader reader(path);
            reader.setAutoTransform(true);
            QSize sz = reader.size();
            if (sz.isValid()) {
                if (reader.transformation() & QImageIOHandler::TransformationRotate90)
                    sz.transpose();
                item.width = sz.width();
                item.height = sz.height();
            }
        }
        found.push_back(std::move(item));
    }

    if (!m_cancelled.loadAcquire()) {
        m_db->syncLocalAssets(m_sourceId, found);
        const int count = found.size();
        QMetaObject::invokeMethod(this, [this, watchedDirs, count] {
            watchDirectories(watchedDirs);
            emit syncProgress(m_sourceId, count, count, QStringLiteral("idle"));
            emit catalogChanged();
        }, Qt::QueuedConnection);
    }

    m_scanning.storeRelease(0);
}

void LocalFolderSource::watchDirectories(const QStringList &dirs) {
    const QStringList existing = m_watcher.directories();
    if (!existing.isEmpty())
        m_watcher.removePaths(existing);
    if (!dirs.isEmpty())
        m_watcher.addPaths(dirs);
}

void LocalFolderSource::requestAsset(const QString &assetId, CacheTier tier, bool highPriority) {
    if (!m_db || !m_cache)
        return;

    const auto assetOpt = m_db->getAsset(m_sourceId, assetId);
    if (!assetOpt || assetOpt->localPath.isEmpty())
        return;

    const LightAsset asset = *assetOpt;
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

    m_pool.start(new LambdaTask([this, assetId, thumbKey, localPath = asset.localPath] {
        if (m_cancelled.loadAcquire())
            return;
        const QString path = m_cache->ensureLocalThumbnail(thumbKey, localPath);
        if (!path.isEmpty() && !m_cancelled.loadAcquire()) {
            QMetaObject::invokeMethod(this, [this, assetId, path] {
                emit assetReady(m_sourceId, assetId, CacheTier::Thumb, path);
            }, Qt::QueuedConnection);
        }
    }), highPriority ? 1 : 0);
}

} // namespace chitra
