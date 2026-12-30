#include "cachemanager.h"

#include <QBuffer>
#include <QColorSpace>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QSaveFile>
#include <QScopeGuard>

#include <utility>

#include "catalogdb.h"

namespace chitra {

namespace {

// Eviction gives up as quickly when chitra-sync writes, and runs again after the next download.
constexpr int kEvictUseWaitMs = 100;

// What isn't a thumbnail or a preview: these share a budget and are cleared together.
const QVector<CacheTier> kFullSizeTiers{CacheTier::Display, CacheTier::Original, CacheTier::Edited, CacheTier::Video};

QString tierDirName(CacheTier tier) {
    switch (tier) {
    case CacheTier::Thumb:    return QStringLiteral("thumbs");
    case CacheTier::Preview:  return QStringLiteral("previews");
    case CacheTier::PreviewSource: return QStringLiteral("preview-sources");
    case CacheTier::Display:  return QStringLiteral("display");
    case CacheTier::Original: return QStringLiteral("originals");
    case CacheTier::Edited:   return QStringLiteral("edited");
    case CacheTier::Video:    return QStringLiteral("videos");
    }
    return QStringLiteral("thumbs");
}

QString sanitizeExt(const QString &ext) {
    QString cleaned = ext.trimmed().toLower();
    if (cleaned.startsWith(QLatin1Char('.')))
        cleaned.remove(0, 1);
    QString safe;
    for (QChar ch : cleaned) {
        if (ch.isLetterOrNumber())
            safe.append(ch);
    }
    return safe.isEmpty() ? QStringLiteral("bin") : safe;
}

} // namespace

CacheManager::CacheManager(CatalogDb *db, const QString &cacheRoot, qint64 originalsBudgetBytes)
    : m_db(db), m_cacheRoot(cacheRoot), m_originalsBudgetBytes(originalsBudgetBytes) {
    QDir().mkpath(m_cacheRoot);
    QFile::setPermissions(m_cacheRoot,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    m_canonicalRoot = QDir(m_cacheRoot).canonicalPath();
}

CacheManager::~CacheManager() = default;

QString CacheManager::canonicalRoot() const {
    return m_canonicalRoot.isEmpty() ? QDir(m_cacheRoot).canonicalPath() : m_canonicalRoot;
}

void CacheManager::setOriginalsBudgetBytes(qint64 bytes) {
    m_originalsBudgetBytes.store(qMax<qint64>(0, bytes), std::memory_order_relaxed);
}

QString CacheManager::shardedRelPath(CacheTier tier, const QString &cacheKey, const QString &ext) {
    const QByteArray digest = QCryptographicHash::hash(cacheKey.toUtf8(), QCryptographicHash::Sha256).toHex();
    const QString hex = QString::fromLatin1(digest);
    return QStringLiteral("%1/%2/%3/%4.%5")
        .arg(tierDirName(tier), hex.mid(0, 2), hex.mid(2, 2), hex, sanitizeExt(ext));
}

QString CacheManager::resolveContainedPath(const QString &canonicalRoot, const QString &relPath) {
    if (relPath.isEmpty() || QDir::isAbsolutePath(relPath) || canonicalRoot.isEmpty())
        return {};
    const QString candidate = QDir::cleanPath(QDir(canonicalRoot).filePath(relPath));
    const QString prefix = canonicalRoot + QLatin1Char('/');
    if (!candidate.startsWith(prefix))
        return {};
    const QFileInfo fi(candidate);
    if (fi.exists() || fi.isSymLink()) {
        const QString canonical = fi.canonicalFilePath();
        if (canonical.isEmpty() || !canonical.startsWith(prefix))
            return {};
        return canonical;
    }
    return candidate;
}

QStringList CacheManager::lookupKeys(const LightAsset &asset, CacheTier tier) {
    QString checksum;
    if (tier == CacheTier::Thumb || tier == CacheTier::Preview)
        checksum = asset.thumbChecksum;
    else if (tier == CacheTier::Display || tier == CacheTier::Edited)
        checksum = asset.editedChecksum;
    else if (tier == CacheTier::Original)
        checksum = asset.originalChecksum;
    if (checksum.isEmpty())
        return {asset.compositeKey()};
    if (tier == CacheTier::Preview) // derived from that thumbnail only
        return {checksum};
    return {checksum, asset.compositeKey()};
}

QString CacheManager::faceCropPath(const QString &cacheRoot, const QString &cropId) {
    const QString hash = QString::fromLatin1(
        QCryptographicHash::hash("icloud|" + cropId.toUtf8(), QCryptographicHash::Sha256).toHex());
    return QDir(cacheRoot).filePath(QStringLiteral("faces/%1/%2/%3.jpg").arg(hash.mid(0, 2), hash.mid(2, 2), hash));
}

QString CacheManager::findPath(const CatalogDb &db, const QString &cacheRoot, const QString &cacheKey,
                               CacheTier tier, QString *error) {
    return findUnder(db, QDir(cacheRoot).canonicalPath(), cacheKey, tier, error);
}

QString CacheManager::findUnder(const CatalogDb &db, const QString &canonicalRoot, const QString &cacheKey,
                                CacheTier tier, QString *error) {
    if (cacheKey.isEmpty())
        return {};
    const QString abs = resolveContainedPath(canonicalRoot, db.lookupCacheRelPath(cacheKey, tier, error));
    return !abs.isEmpty() && QFileInfo::exists(abs) ? abs : QString();
}

QString CacheManager::lookupPath(const QString &cacheKey, CacheTier tier, bool touchLru,
                                 const CatalogDb *reader) const {
    if (!m_db)
        return {};
    const QString abs = findUnder(reader ? *reader : *m_db, canonicalRoot(), cacheKey, tier);
    if (touchLru)
        noteUse(abs, cacheKey, tier);
    return abs;
}

void CacheManager::noteUse(const QString &absPath, const QString &cacheKey, CacheTier tier) const {
    if (absPath.isEmpty() || cacheKey.isEmpty() || tier == CacheTier::Thumb
        || tier == CacheTier::Preview || tier == CacheTier::PreviewSource)
        return;
    {
        QMutexLocker lock(&m_usesMutex);
        m_uses.insert(QDir(canonicalRoot()).relativeFilePath(absPath),
                      {cacheKey, tier, QDateTime::currentMSecsSinceEpoch()});
        if (std::exchange(m_usesWriteQueued, true))
            return;
    }
    if (m_scheduleUseWrite)
        m_scheduleUseWrite();
}

CacheManager::ViewerPaths CacheManager::lookupViewerPaths(const QString &sourceId, const QString &assetId,
                                                          const CatalogDb *reader) const {
    ViewerPaths out;
    if (!m_db)
        return out;
    const QString root = canonicalRoot();
    const QString compositeKey = sourceId + QLatin1Char('|') + assetId;
    const CatalogDb::ViewerCacheRelPaths rel = (reader ? *reader : *m_db).lookupViewerCacheRelPaths(sourceId, assetId);
    const auto resolve = [&](const QString &relPath) {
        const QString abs = resolveContainedPath(root, relPath);
        return !abs.isEmpty() && QFileInfo::exists(abs) ? abs : QString();
    };
    const auto pick = [&](const QString &primaryRel, const QString &primaryKey,
                          const QString &fallbackRel, QString *matchedKey) -> QString {
        if (!primaryRel.isEmpty()) {
            if (const QString abs = resolve(primaryRel); !abs.isEmpty()) {
                *matchedKey = primaryKey;
                return abs;
            }
        }
        if (!fallbackRel.isEmpty()) {
            if (const QString abs = resolve(fallbackRel); !abs.isEmpty()) {
                *matchedKey = compositeKey;
                return abs;
            }
        }
        return {};
    };
    out.displayPath = pick(rel.displayChecksumRelPath, rel.displayChecksumKey,
                           rel.displayCompositeRelPath, &out.displayKey);
    out.originalPath = pick(rel.originalChecksumRelPath, rel.originalChecksumKey,
                            rel.originalCompositeRelPath, &out.originalKey);
    return out;
}

void CacheManager::writeUses(int waitMs) {
    QHash<QString, Use> uses;
    {
        QMutexLocker lock(&m_usesMutex);
        m_usesWriteQueued = false; // one noted from here on asks for a write of its own
        uses = m_uses;
    }
    if (uses.isEmpty() || !m_useWriterMutex.tryLock(waitMs))
        return;
    const auto unlock = qScopeGuard([this] { m_useWriterMutex.unlock(); });
    // Kept open: opening one checks the schema, which costs more than the writes.
    if (!m_useWriter)
        m_useWriter = std::make_unique<CatalogDb>(m_db->dbPath());
    if (!m_useWriter->openExisting())
        return;
    for (auto it = uses.cbegin(); it != uses.cend(); ++it) {
        if (!m_useWriter->touchCacheEntry(it->key, it->tier, it->epochMs, waitMs))
            return; // still locked: so would the others be
        QMutexLocker lock(&m_usesMutex);
        if (const auto now = m_uses.constFind(it.key()); now != m_uses.cend() && now->epochMs == it->epochMs)
            m_uses.erase(now);
    }
}

QString CacheManager::storeBytes(const QString &cacheKey, CacheTier tier,
                                 const QString &ext, const QByteArray &data, QString *errorOut) {
    if (!m_db || cacheKey.isEmpty()) {
        if (errorOut)
            *errorOut = QStringLiteral("Invalid cache key or database");
        return {};
    }

    const QString rel = shardedRelPath(tier, cacheKey, ext);
    const QString abs = QDir(m_cacheRoot).filePath(rel);
    const QFileInfo fi(abs);
    if (!fi.dir().exists() && !QDir().mkpath(fi.absolutePath())) {
        if (errorOut)
            *errorOut = QStringLiteral("Failed to create cache directory: %1").arg(fi.absolutePath());
        return {};
    }

    // Atomic write with QSaveFile (no direct-write fallback, per Omarchy convention).
    QSaveFile file(abs);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
        if (errorOut)
            *errorOut = file.errorString();
        return {};
    }

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool recorded = m_db->recordCacheEntry(cacheKey, tier, rel, data.size(), now);
    if (!recorded && tier == CacheTier::Preview)
        return {};
    if (tier != CacheTier::Thumb && tier != CacheTier::Preview && tier != CacheTier::PreviewSource)
        enforceOriginalsBudget(cacheKey, tier);
    return abs;
}

QString CacheManager::registerExistingFile(const QString &cacheKey, CacheTier tier,
                                           const QString &relPath, bool enforceBudget) {
    if (!m_db || cacheKey.isEmpty() || relPath.isEmpty())
        return {};
    const QString abs = resolveContainedPath(relPath);
    if (abs.isEmpty())
        return {};
    const QFileInfo fi(abs);
    if (!fi.isFile())
        return {};
    if (m_db->lookupCacheRelPath(cacheKey, tier) != relPath) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        m_db->recordCacheEntry(cacheKey, tier, relPath, fi.size(), now);
    }
    if (enforceBudget && tier != CacheTier::Thumb && tier != CacheTier::Preview && tier != CacheTier::PreviewSource)
        enforceOriginalsBudget(cacheKey, tier);
    return QFileInfo::exists(abs) ? abs : QString();
}

int CacheManager::enforceOriginalsBudget(const QString &excludeKey,
                                         std::optional<CacheTier> excludeTier, const QSet<QString> &keep) {
    if (!m_db)
        return 0;
    const qint64 budget = m_originalsBudgetBytes.load(std::memory_order_relaxed);
    // Also those an earlier write gave up on: nothing else would try them again.
    writeUses(kEvictUseWaitMs);
    QSet<QString> kept = keep;
    {
        // The catalog doesn't know yet that these were just used.
        QMutexLocker lock(&m_usesMutex);
        for (auto it = m_uses.cbegin(); it != m_uses.cend(); ++it)
            kept.insert(it.key());
    }
    const QStringList victims = m_db->evictTiersOverBudget(
        kFullSizeTiers, budget, excludeKey, excludeTier, kept);
    for (const QString &rel : victims) {
        const QString abs = resolveContainedPath(rel);
        if (!abs.isEmpty())
            QFile::remove(abs);
    }
    return victims.size();
}

int CacheManager::clearOriginalsTier() {
    if (!m_db)
        return 0;
    const QStringList removed = m_db->clearTiers(kFullSizeTiers);
    for (const QString &rel : removed) {
        const QString abs = resolveContainedPath(rel);
        if (!abs.isEmpty())
            QFile::remove(abs);
    }
    return removed.size();
}

qint64 CacheManager::thumbnailsBytes() const {
    return m_db ? m_db->tierTotalBytes(CacheTier::Thumb) : 0;
}

qint64 CacheManager::originalsTierBytes() const {
    return m_db ? m_db->tierTotalBytes(kFullSizeTiers) : 0;
}

bool CacheManager::discardPreviewSource(const QString &cacheKey) {
    if (!m_db)
        return false;
    const QString rel = shardedRelPath(CacheTier::PreviewSource, cacheKey, QStringLiteral("jpg"));
    const QString path = QDir(m_cacheRoot).filePath(rel);
    // Never remove a path injected into cache_entries outside this working tier.
    const QString canonical = QFileInfo(path).canonicalFilePath();
    if ((!canonical.isEmpty() && !canonical.startsWith(canonicalRoot() + QLatin1Char('/')))
        || !m_db->removeCacheEntry(cacheKey, CacheTier::PreviewSource, rel))
        return false;
    return !QFileInfo::exists(path) || QFile::remove(path);
}

QString CacheManager::ensurePreview(const QString &cacheKey, const QString &thumbnailPath) {
    const QString existing = lookupPath(cacheKey, CacheTier::Preview, false);
    if (!existing.isEmpty() && !decodeImage(existing, QSize(192, 192), Qt::KeepAspectRatio).isNull())
        return existing;
    QImage image = decodeImage(thumbnailPath, QSize(192, 192), Qt::KeepAspectRatio);
    if (image.isNull())
        return {};
    // Some image plugins ignore scaledSize. Bound the final saved dimensions too.
    if (image.width() > 192 || image.height() > 192)
        image = image.scaled(192, 192, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "JPEG", 60))
        return {};
    const QString saved = storeBytes(cacheKey, CacheTier::Preview, QStringLiteral("jpg"), bytes);
    // The sidecar may be removing the library. It deletes the rows, then the files, previews
    // last: one saved too late for it to see finds its own file gone. The thumbnail cap
    // deletes that file too, but the photo is still in the catalog then and needs its preview.
    if (!saved.isEmpty() && !QFileInfo::exists(thumbnailPath) && !m_db->thumbnailInUse(cacheKey)) {
        m_db->removeCacheEntry(cacheKey, CacheTier::Preview,
                               shardedRelPath(CacheTier::Preview, cacheKey, QStringLiteral("jpg")));
        QFile::remove(saved);
        return {};
    }
    return saved;
}

namespace {
// The size decodeImage() has `reader` decode to when the image (as shown, after an EXIF
// rotation) is bigger than `targetSize`; invalid when it decodes at its own size.
QSize scaledDecodeSize(QImageReader &reader, const QSize &targetSize, Qt::AspectRatioMode scaleMode) {
    if (!targetSize.isValid() || targetSize.width() <= 0 || targetSize.height() <= 0)
        return {};
    QSize srcSize = reader.size();
    if (!srcSize.isValid() || srcSize.isEmpty())
        return {};
    // Account for 90/270-degree EXIF rotations before computing scaled decode bounds.
    const bool rotated = reader.transformation() & QImageIOHandler::TransformationRotate90;
    if (rotated)
        srcSize.transpose();
    if (srcSize.width() <= targetSize.width() && srcSize.height() <= targetSize.height())
        return {};
    QSize scaled = srcSize.scaled(targetSize, scaleMode);
    if (rotated)
        scaled.transpose();
    return scaled;
}
} // namespace

qint64 CacheManager::decodedBytes(const QString &filePath, const QSize &targetSize, Qt::AspectRatioMode scaleMode) {
    QImageReader reader(filePath);
    reader.setAutoTransform(true);
    QSize size = scaledDecodeSize(reader, targetSize, scaleMode);
    if (!size.isValid())
        size = reader.size();
    return size.isValid() && !size.isEmpty() ? qint64(size.width()) * size.height() * 4 : -1;
}

qint64 CacheManager::readBytes(const QImageReader &reader, const QSize &scaled) {
    QSize size = reader.size();
    if (!size.isValid())
        return 0; // Qt's JPEG reader gives no format then, but whatever was in memory
    if (scaled.isValid() && !scaled.isEmpty() && reader.supportsOption(QImageIOHandler::ScaledSize)) {
        if (reader.format() == "jpeg") { // decodes at 1/1, 1/2, 1/4 or 1/8, then scales
            const int by = qMin(size.width() / scaled.width(), size.height() / scaled.height());
            const int denom = by >= 8 ? 8 : by >= 4 ? 4 : by >= 2 ? 2 : 1;
            size = QSize((size.width() + denom - 1) / denom, (size.height() + denom - 1) / denom);
        } else {
            size = scaled;
        }
    }
    const QImage::Format format = reader.imageFormat();
    const bool known = format > QImage::Format_Invalid && format < QImage::NImageFormats;
    const int bits = qMax<int>(32, known ? QImage::toPixelFormat(format).bitsPerPixel() : 0); // Qt's limit counts so too
    return qint64(size.width()) * size.height() * bits / 8;
}

QImage CacheManager::decodeImage(const QString &filePath, const QSize &targetSize, Qt::AspectRatioMode scaleMode) {
    QImageReader reader(filePath);
    reader.setAutoTransform(true);
    const QSize scaled = scaledDecodeSize(reader, targetSize, scaleMode);
    if (readBytes(reader, scaled) > kMaxDecodeBytes)
        return {};
    if (scaled.isValid())
        reader.setScaledSize(scaled);

    QImage img = reader.read();
    if (img.isNull())
        return {};

    // Convert Display P3 / wide-gamut iPhone photos to sRGB so colors match on Linux desktops.
    if (img.colorSpace().isValid() && img.colorSpace() != QColorSpace::SRgb)
        img.convertToColorSpace(QColorSpace::SRgb);

    return img;
}

} // namespace chitra
