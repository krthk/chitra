// Two-tier disk cache: Tier 1 pinned sharded thumbnails, Tier 2 LRU display/originals.

#pragma once

#include <QByteArray>
#include <QHash>
#include <QImage>
#include <QImageReader>
#include <QMutex>
#include <QSize>
#include <QSet>
#include <QString>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

#include "types.h"

namespace chitra {

class CatalogDb;

class CacheManager {
public:
    static constexpr qint64 kDefaultOriginalsBudgetBytes = 4LL * 1024 * 1024 * 1024; // 4 GiB

    CacheManager(CatalogDb *db, const QString &cacheRoot,
                 qint64 originalsBudgetBytes = kDefaultOriginalsBudgetBytes);

    ~CacheManager();

    QString cacheRoot() const { return m_cacheRoot; }
    qint64 originalsBudgetBytes() const { return m_originalsBudgetBytes.load(std::memory_order_relaxed); }
    // Takes effect at the next enforceOriginalsBudget(); Backend's cache-limit pass sets it.
    void setOriginalsBudgetBytes(qint64 bytes);

    // Deterministic sharded relative path: <tier>/<h0..1>/<h2..3>/<hash>.<ext>
    static QString shardedRelPath(CacheTier tier, const QString &cacheKey, const QString &ext);

    // Returns the absolute path if present on disk and recorded in cache_entries (or at the deterministic location).
    // touchLru notes a larger file as just used, on any thread: writeUses() records it, and until
    // then eviction leaves the file alone.
    // `reader`: another connection to the same catalog to look in, not the shared one.
    QString lookupPath(const QString &cacheKey, CacheTier tier, bool touchLru = true,
                       const CatalogDb *reader = nullptr) const;
    struct ViewerPaths {
        QString displayPath;
        QString displayKey;
        QString originalPath;
        QString originalKey;
    };
    // Resolves the viewer's cached display and (for unedited photos) original files in one
    // SQLite statement without touching LRU, falling back to the composite key if the primary
    // file is missing or rejected.
    ViewerPaths lookupViewerPaths(const QString &sourceId, const QString &assetId,
                                  const CatalogDb *reader = nullptr) const;
    // Notes a larger cached file as just used for LRU (same bookkeeping as lookupPath(..., true)).
    void noteUse(const QString &absPath, const QString &cacheKey, CacheTier tier) const;
    // Called, on the thread that noted a use, when writeUses() should run on a pool thread. Set
    // before other threads look files up; without it uses are recorded by the next eviction.
    void setUseWriteScheduler(std::function<void()> schedule) { m_scheduleUseWrite = std::move(schedule); }
    // Records the noted uses, waiting for chitra-sync's write lock on a connection of its own.
    // A use that can't be written stays noted for the next call, or the next eviction.
    void writeUses(int waitMs = 5000);
    // The same lookup for a reader that must not change the cache or its database.
    // *error (if given) is set when the database can't be read, rather than has no entry.
    static QString findPath(const CatalogDb &db, const QString &cacheRoot, const QString &cacheKey, CacheTier tier,
                            QString *error = nullptr);

    // The keys an asset's image can be cached under in a tier, the current one first.
    static QStringList lookupKeys(const LightAsset &asset, CacheTier tier);

    // Where chitra-sync keeps iCloud's picture of a face (019), as face_crop_rel_path in its db.py. It has no
    // entry in cache_entries.
    static QString faceCropPath(const QString &cacheRoot, const QString &cropId);

    // Atomically writes bytes via QSaveFile (no direct-write fallback), records in DB, and enforces Tier 2 LRU.
    QString storeBytes(const QString &cacheKey, CacheTier tier,
                       const QString &ext, const QByteArray &data, QString *errorOut = nullptr);

    // Registers a file already written atomically into cacheRoot/relPath (e.g. by chitra-sync).
    // Does not run Tier 2 LRU eviction synchronously by default so GUI callbacks stay non-blocking.
    QString registerExistingFile(const QString &cacheKey, CacheTier tier,
                                 const QString &relPath, bool enforceBudget = false);

    // Evicts oldest display/original entries if combined size exceeds budget; never evicts Tier 1 thumbs.
    // Optional (excludeKey, excludeTier) protects a newly written entry even if larger than the budget,
    // and `keep` the files at these paths under the cache root. Not on the GUI thread: it first
    // records the noted uses.
    int enforceOriginalsBudget(const QString &excludeKey = QString(),
                               std::optional<CacheTier> excludeTier = std::nullopt,
                               const QSet<QString> &keep = {});

    // Removes all display and original cache entries from disk and DB; keeps Tier 1 thumbs pinned.
    int clearOriginalsTier();

    qint64 thumbnailsBytes() const;
    qint64 originalsTierBytes() const;

    // Decodes any Qt/kimageformats-supported image (JPEG, PNG, HEIC/HEIF, AVIF, WebP) with
    // EXIF auto-transform, optional target downscale, and Display P3 -> sRGB color conversion.
    static QImage decodeImage(const QString &filePath, const QSize &targetSize = QSize(),
                              Qt::AspectRatioMode scaleMode = Qt::KeepAspectRatioByExpanding);
    // Bytes decodeImage() with the same arguments would decode to, from the file's header
    // (4 per pixel); -1 if the header can't be read.
    static qint64 decodedBytes(const QString &filePath, const QSize &targetSize,
                               Qt::AspectRatioMode scaleMode = Qt::KeepAspectRatioByExpanding);

    // Bytes that reading takes: the whole picture, or `scaled` where the format shrinks while decoding.
    static qint64 readBytes(const QImageReader &reader, const QSize &scaled);
    // Qt's own limit for one picture, which decodeImage() keeps when exports raise it.
    static constexpr qint64 kMaxDecodeBytes = 256 << 20;

    // Derived, persistent preview; callers run decoding/writes off the GUI thread.
    // Maximum edge 192 px, JPEG quality 60. Never participates in larger-image eviction.
    QString ensurePreview(const QString &cacheKey, const QString &thumbnailPath);
    bool discardPreviewSource(const QString &cacheKey);


private:
    // Resolves a relative path strictly inside the cache root, given by its canonical path
    // (rejects absolute paths and escapes).
    static QString resolveContainedPath(const QString &canonicalRoot, const QString &relPath);
    QString resolveContainedPath(const QString &relPath) const { return resolveContainedPath(canonicalRoot(), relPath); }
    int removeFiles(const QStringList &relPaths) const; // how many were given
    static QString findUnder(const CatalogDb &db, const QString &canonicalRoot, const QString &cacheKey,
                             CacheTier tier, QString *error = nullptr);
    // Resolved once: every lookup needs it, and it costs a system call per folder above the root.
    QString canonicalRoot() const;

    struct Use {
        QString key;
        CacheTier tier;
        qint64 epochMs;
    };

    CatalogDb *m_db = nullptr;
    QString m_cacheRoot;
    QString m_canonicalRoot; // empty when the root couldn't be made at startup
    std::function<void()> m_scheduleUseWrite;
    QMutex m_useWriterMutex; // one writer at a time, on the connection below
    std::unique_ptr<CatalogDb> m_useWriter;
    mutable QMutex m_usesMutex;
    mutable QHash<QString, Use> m_uses; // by path under the cache root
    mutable bool m_usesWriteQueued = false;
    std::atomic<qint64> m_originalsBudgetBytes{kDefaultOriginalsBudgetBytes};
};

} // namespace chitra
