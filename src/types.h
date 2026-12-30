// Lightweight shared data types for Chitra's catalog, cache, and row model.

#pragma once

#include <QDateTime>
#include <QString>
#include <QTimeZone>
#include <QtGlobal>

#include <cstdint>
#include <utility>

namespace chitra {

enum AssetFlag : quint8 {
    FlagNone      = 0,
    FlagFavorite  = 1 << 0,
    FlagVideo     = 1 << 1,
    FlagLivePhoto = 1 << 2,
    FlagEdited    = 1 << 3,
    FlagShared    = 1 << 4,
    // For picking covers (heropicker.h) only: what a GridAsset has of the filename (CatalogDb::streamGridAssets),
    // and what assets.media_kinds says where a cover is picked without one.
    FlagScreenshotName = 1 << 5,
    FlagPngName        = 1 << 6,
    FlagPanorama       = 1 << 7,
};

// What the image index says of a photo as a cover (#843, docs/architecture.md). As made: not scored.
struct PhotoLook {
    qint16 look = 0;   // points as a cover
    qint16 place = 0;  // more points for showing where it was taken
    qint8 focusX = -1; // where its faces are, in percent of the picture; -1: none
    qint8 focusY = -1;
};

// The same as QML gets it, 0 to 1: the middle where there are no faces.
inline double focusPoint(qint8 percent) {
    return percent < 0 ? 0.5 : percent / 100.0;
}

// The library switcher's choice (#22): the user's own library, the iCloud Shared Library, or both.
enum class Library : quint8 { Both, Personal, Shared };

enum class CacheTier {
    Thumb,
    Preview,
    PreviewSource,
    Display,
    Original,
    Edited, // an edited photo as edited, in full resolution
    Video,
};

// The wall clock where a photo was taken, which is how its capture time is always shown.
inline QDateTime captureTime(qint64 epochMs, int tzOffsetSec) {
    return QDateTime::fromMSecsSinceEpoch(epochMs, QTimeZone::fromSecondsAheadOfUtc(tzOffsetSec));
}

inline QString cacheTierName(CacheTier tier) {
    switch (tier) {
    case CacheTier::Thumb:    return QStringLiteral("thumb");
    case CacheTier::Preview:  return QStringLiteral("preview");
    case CacheTier::PreviewSource: return QStringLiteral("preview_source");
    case CacheTier::Display:  return QStringLiteral("display");
    case CacheTier::Original: return QStringLiteral("original");
    case CacheTier::Edited:   return QStringLiteral("edited");
    case CacheTier::Video:    return QStringLiteral("video");
    }
    return QStringLiteral("thumb");
}

// Someone named in iCloud Photos (019), with one of iCloud's pictures of their face.
struct NamedPerson {
    QString id;
    QString name;
    QString crop;        // face_crops.crop_id of a picture in the cache; empty: none
    QString cropVersion; // its checksum
    bool pet = false;    // never matched by face
    bool operator==(const NamedPerson &o) const {
        return id == o.id && name == o.name && crop == o.crop && cropVersion == o.cropVersion && pet == o.pet;
    }
};

// One photo with its text as QStrings, for work on a single photo. The grid holds GridAssets
// (catalogsnapshot.h) and makes one of these on demand.
struct LightAsset {
    QString sourceId;
    QString assetId;
    QString zoneName;
    QString filename;
    QString thumbChecksum;
    QString editedChecksum;
    QString originalChecksum;
    qint64 captureEpochMs = 0;
    qint64 addedEpochMs = 0;
    int tzOffsetSec = 0;
    int localDay = 0; // YYYYMMDD in capture-local time
    int width = 0;
    int height = 0;
    quint8 flags = FlagNone;
    quint16 durationSec = 0; // videos: runtime rounded to seconds, 0 = unknown

    bool isFavorite() const { return (flags & FlagFavorite) != 0; }
    bool isVideo() const { return (flags & FlagVideo) != 0; }
    bool isLivePhoto() const { return (flags & FlagLivePhoto) != 0; }
    bool isEdited() const { return (flags & FlagEdited) != 0; }
    bool isShared() const { return (flags & FlagShared) != 0; }

    // Stable composite key for image provider URLs and cache lookups.
    QString compositeKey() const { return sourceId + QLatin1Char('|') + assetId; }
};

// The source and the asset id of a composite key; both empty if it has none.
inline std::pair<QString, QString> splitCompositeKey(const QString &key) {
    const qsizetype bar = key.indexOf(QLatin1Char('|'));
    if (bar <= 0)
        return {};
    return {key.left(bar), key.mid(bar + 1)};
}

// assets.duration_ms -> whole seconds for the grid: rounded, at least 1 s for any real
// runtime, clamped to quint16 (18 h; longer videos don't come from a phone).
inline quint16 durationSecFromMs(qint64 ms) {
    if (ms <= 0)
        return 0;
    const qint64 sec = qMax<qint64>(1, (ms + 500) / 1000);
    return quint16(qMin<qint64>(sec, 0xFFFF));
}

// "0:07", "12:34", "1:02:05". Digits and ':' are the same in every UI language.
inline QString videoDurationText(int seconds) {
    if (seconds <= 0)
        return QString();
    const int h = seconds / 3600;
    const int m = (seconds / 60) % 60;
    const int s = seconds % 60;
    if (h > 0)
        return QStringLiteral("%1:%2:%3").arg(h).arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2").arg(m).arg(s, 2, 10, QLatin1Char('0'));
}

struct SourceInfo {
    QString sourceId;
    QString kind; // "icloud" | "icloud_shared"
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
    bool canPost = false; // a Shared Album that takes the user's posts
};

// Compact geospatial entry loaded off the GUI thread ONLY when Map view is open.
// The smallest box that holds some places, in degrees.
struct GeoBounds {
    double minLat = 0.0, maxLat = 0.0, minLon = 0.0, maxLon = 0.0;
};

struct GeoAsset {
    QString sourceId;
    QString assetId;
    QString filename;
    qint64 captureEpochMs = 0;
    double latitude = 0.0;
    double longitude = 0.0;
    quint8 flags = FlagNone;
    qint32 localDay = 0; // yyyymmdd where it was taken; 0 if unknown
    PhotoLook look = {};
    qint16 coverScore = 0; // as the cover of a place, from all of these (MapController)

    bool isVideo() const { return (flags & FlagVideo) != 0; }
    bool isLivePhoto() const { return (flags & FlagLivePhoto) != 0; }
    bool isFavorite() const { return (flags & FlagFavorite) != 0; }
    QString compositeKey() const { return sourceId + QLatin1Char('|') + assetId; }
};

} // namespace chitra
