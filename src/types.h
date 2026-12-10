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

} // namespace chitra
