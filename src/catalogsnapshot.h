// Immutable in-RAM catalog index shared by PhotoRowModel (GUI thread) and CatalogLoader (worker).
//
// A snapshot holds one GridAsset per visible photo in grid order (newest first) and the
// per-day groups the row layout is derived from. Rows are never stored: PhotoRowModel maps
// a row to (day, tile row) for the current column count in O(log days), so a resize only
// recomputes one offset per day.

#pragma once

#include <QByteArray>
#include <QSet>
#include <QString>
#include <QVector>
#include <QtGlobal>

#include <memory>
#include <string_view>

#include "types.h"

namespace chitra {

// One photo as the grid needs it. All text lives in one UTF-8 buffer (one allocation per
// photo instead of eight QStrings), so loading, copying and merging stay cheap at 300k.
struct GridAsset {
    enum Field {
        SourceId,
        AssetId,
        Filename,
        ThumbChecksum,
        EditedChecksum,
        OriginalChecksum,
        LocalPath,
        FieldCount,
    };

    QByteArray text; // the fields above in order, each followed by '\0'; empty until loaded
    qint64 captureEpochMs = 0;
    qint64 addedEpochMs = 0;
    int localDay = 0;
    int width = 0;
    int height = 0;
    quint8 flags = FlagNone;
    quint16 durationSec = 0; // see LightAsset::durationSec; sits in what was tail padding

    bool isLoaded() const { return !text.isEmpty(); }
    std::string_view field(Field f) const;
    QString string(Field f) const;
    QString sourceId() const { return string(SourceId); }
    QString assetId() const { return string(AssetId); }
    QString compositeKey() const;
    // sourceId + '|' + assetId compared without building the key.
    bool hasKey(std::string_view sourceId, std::string_view assetId) const;

    bool isFavorite() const { return (flags & FlagFavorite) != 0; }
    bool isVideo() const { return (flags & FlagVideo) != 0; }
    bool isLivePhoto() const { return (flags & FlagLivePhoto) != 0; }
    bool isEdited() const { return (flags & FlagEdited) != 0; }
    bool isShared() const { return (flags & FlagShared) != 0; }
    bool isLocal() const { return (flags & FlagLocal) != 0; }

    // Packs the text fields; strings are taken as UTF-8.
    static QByteArray packText(std::string_view sourceId, std::string_view assetId, std::string_view filename,
                               std::string_view thumbChecksum, std::string_view editedChecksum,
                               std::string_view originalChecksum, std::string_view localPath);
    static GridAsset fromLightAsset(const LightAsset &a);
    LightAsset toLightAsset() const;

    bool operator==(const GridAsset &o) const;
    bool operator!=(const GridAsset &o) const { return !(*this == o); }
};

// True when a sorts before b in grid order: local_day DESC, capture_epoch_ms DESC, asset_id DESC
// (asset_id compared bytewise, as SQLite's BINARY collation does).
bool gridOrderBefore(const GridAsset &a, const GridAsset &b);

struct DayGroup {
    int localDay = 0;
    int first = 0; // index of the day's first asset
    int count = 0;
};

// The UI read filter (All/Favorites/Album, source, and whether parked local folders show).
struct CatalogFilter {
    QString sourceId;
    bool favoritesOnly = false;
    bool includeLocal = true;
    QString albumSourceId;
    QString albumId;

    bool isAlbum() const { return !albumId.isEmpty(); }

    bool operator==(const CatalogFilter &o) const {
        return sourceId == o.sourceId && favoritesOnly == o.favoritesOnly
            && includeLocal == o.includeLocal
            && albumSourceId == o.albumSourceId && albumId == o.albumId;
    }
};

// Everything besides the grid rows that a catalog read refreshes, read on the loader
// thread so the GUI never queries SQLite for them.
struct CatalogCounts {
    int all = 0;
    int favorites = 0;
    int newSince = 0;
    qint64 newestAddedMs = 0; // latest added time among the newSince photos
    int geo = 0;
    QVector<SourceInfo> sources; // sidebar sources with live item counts
};

struct CatalogSnapshot {
    QVector<GridAsset> items; // size == total photos; entries at >= loaded are placeholders
    QVector<DayGroup> days;   // strictly decreasing localDay
    int loaded = 0;           // items[0, loaded) carry data (startup fills the rest in chunks)
    qint64 maxRowid = 0;      // assets.rowid high-water mark this snapshot was read at

    int size() const { return int(items.size()); }
    bool fullyLoaded() const { return loaded >= items.size(); }

    // Rebuilds days from items' localDay (items must already be grouped by day).
    void rebuildDays();
    // Days from (localDay, count) pairs in grid order; items are sized to the total.
    void setSkeleton(const QVector<QPair<int, int>> &dayCounts);
    // Index of the day containing asset index i (binary search), or -1.
    int dayOfAsset(int i) const;
    // True when days are strictly decreasing, which run diffing relies on.
    bool daysMonotonic() const;
};

using SnapshotPtr = std::shared_ptr<CatalogSnapshot>;

// A stretch of days replaced between two snapshots: old days [oldBegin, oldEnd) become new
// days [newBegin, newEnd). Days between runs are identical in both snapshots.
struct DayRun {
    int oldBegin = 0;
    int oldEnd = 0;
    int newBegin = 0;
    int newEnd = 0;
};

// Days (by localDay) whose photos differ between the snapshots, or that exist in only one.
QSet<int> changedDays(const CatalogSnapshot &oldSnap, const CatalogSnapshot &newSnap);
// Groups the touched days into runs. Both snapshots' days must be monotonic.
QVector<DayRun> dayRuns(const QVector<DayGroup> &oldDays, const QVector<DayGroup> &newDays, const QSet<int> &touched);
// base plus newly inserted photos (any order), as a new snapshot. Days that received photos
// are added to touched.
SnapshotPtr mergeInserted(const CatalogSnapshot &base, QVector<GridAsset> inserted, QSet<int> *touched);

} // namespace chitra
