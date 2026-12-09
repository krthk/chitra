// Two-tier disk cache: Tier 1 pinned sharded thumbnails, Tier 2 LRU display/originals.

#pragma once

#include <QByteArray>
#include <QImage>
#include <QSize>
#include <QString>

#include "types.h"

namespace chitra {

class CatalogDb;

class CacheManager {
public:
    static constexpr qint64 kDefaultOriginalsBudgetBytes = 4LL * 1024 * 1024 * 1024; // 4 GiB

    CacheManager(CatalogDb *db, const QString &cacheRoot,
                 qint64 originalsBudgetBytes = kDefaultOriginalsBudgetBytes);

    QString cacheRoot() const { return m_cacheRoot; }
    qint64 originalsBudgetBytes() const { return m_originalsBudgetBytes; }
    void setOriginalsBudgetBytes(qint64 bytes);

    // Deterministic sharded relative path: <tier>/<h0..1>/<h2..3>/<hash>.<ext>
    static QString shardedRelPath(CacheTier tier, const QString &cacheKey, const QString &ext);

    // Returns the absolute path if present on disk and recorded in cache_entries (or at the deterministic location).
    QString lookupPath(const QString &cacheKey, CacheTier tier, bool touchLru = true) const;

    // Atomically writes bytes via QSaveFile (no direct-write fallback), records in DB, and enforces Tier 2 LRU.
    QString storeBytes(const QString &cacheKey, CacheTier tier,
                       const QString &ext, const QByteArray &data, QString *errorOut = nullptr);

    // Registers a file already written atomically into cacheRoot/relPath (e.g. by chitra-sync).
    QString registerExistingFile(const QString &cacheKey, CacheTier tier, const QString &relPath);

    // Evicts oldest display/original entries if combined size exceeds budget; never evicts Tier 1 thumbs.
    int enforceOriginalsBudget();

    qint64 thumbnailsBytes() const;
    qint64 originalsTierBytes() const;

    // Decodes any Qt/kimageformats-supported image (JPEG, PNG, HEIC/HEIF, AVIF, WebP) with
    // EXIF auto-transform, optional target downscale, and Display P3 -> sRGB color conversion.
    static QImage decodeImage(const QString &filePath, const QSize &targetSize = QSize());

    // Saves a scaled JPEG thumbnail for a local image file into Tier 1.
    QString ensureLocalThumbnail(const QString &cacheKey, const QString &localFilePath, int maxDim = 480);

private:
    CatalogDb *m_db = nullptr;
    QString m_cacheRoot;
    qint64 m_originalsBudgetBytes = kDefaultOriginalsBudgetBytes;
};

} // namespace chitra
