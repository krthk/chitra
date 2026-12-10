// Lightweight shared data types for Chitra's catalog, cache, and row model.

#pragma once

#include <QString>
#include <QtGlobal>

#include <cstdint>

namespace chitra {

enum AssetFlag : quint8 {
    FlagNone      = 0,
    FlagFavorite  = 1 << 0,
    FlagVideo     = 1 << 1,
    FlagLivePhoto = 1 << 2,
    FlagEdited    = 1 << 3,
    FlagShared    = 1 << 4,
    FlagLocal     = 1 << 5,
};

enum class CacheTier {
    Thumb,
    Display,
    Original,
    Video,
};

inline QString cacheTierName(CacheTier tier) {
    switch (tier) {
    case CacheTier::Thumb:    return QStringLiteral("thumb");
    case CacheTier::Display:  return QStringLiteral("display");
    case CacheTier::Original: return QStringLiteral("original");
    case CacheTier::Video:    return QStringLiteral("video");
    }
    return QStringLiteral("thumb");
}

// Compact in-memory representation held by PhotoRowModel (~50k items fit in a few MB).
struct LightAsset {
    QString sourceId;
    QString assetId;
    QString zoneName;
    QString filename;
    QString thumbChecksum;
    QString editedChecksum;
    QString originalChecksum;
    QString localPath;
    qint64 captureEpochMs = 0;
    qint64 addedEpochMs = 0;
    int tzOffsetSec = 0;
    int localDay = 0; // YYYYMMDD in capture-local time
    int width = 0;
    int height = 0;
    quint8 flags = FlagNone;

    bool isFavorite() const { return (flags & FlagFavorite) != 0; }
    bool isVideo() const { return (flags & FlagVideo) != 0; }
    bool isLivePhoto() const { return (flags & FlagLivePhoto) != 0; }
    bool isEdited() const { return (flags & FlagEdited) != 0; }
    bool isShared() const { return (flags & FlagShared) != 0; }
    bool isLocal() const { return (flags & FlagLocal) != 0; }

    // Stable composite key for image provider URLs and cache lookups.
    QString compositeKey() const { return sourceId + QLatin1Char('|') + assetId; }
};

struct SourceInfo {
    QString sourceId;
    QString kind; // "icloud" | "local"
    QString label;
    QString configJson;
    qint64 lastOpenedEpochMs = 0;
    int itemCount = 0;
};

struct DateBucket {
    int year = 0;
    int month = 0;
    int count = 0;
    int firstRow = 0;
};

struct AlbumInfo {
    QString sourceId;
    QString albumId;
    QString zoneName;
    QString kind; // "album" | "folder" | "shared"
    QString title;
    QString parentId;
    int position = 0;
    bool sortAscending = true;
    QString coverAssetId;
    int itemCount = 0;
    qint64 lastUpdatedEpochMs = 0;
    qint64 remoteUpdatedEpochMs = 0;
};

// Compact geospatial entry loaded off the GUI thread ONLY when Map view is open.
struct GeoAsset {
    QString sourceId;
    QString assetId;
    QString filename;
    QString thumbChecksum;
    qint64 captureEpochMs = 0;
    double latitude = 0.0;
    double longitude = 0.0;
    quint8 flags = FlagNone;

    bool isVideo() const { return (flags & FlagVideo) != 0; }
    bool isLivePhoto() const { return (flags & FlagLivePhoto) != 0; }
    bool isFavorite() const { return (flags & FlagFavorite) != 0; }
    bool isLocal() const { return (flags & FlagLocal) != 0; }
    QString compositeKey() const { return sourceId + QLatin1Char('|') + assetId; }
};

} // namespace chitra
