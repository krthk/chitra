// Immutable in-RAM catalog index shared by PhotoRowModel (GUI thread) and CatalogLoader (worker).
//
// A snapshot holds one GridAsset per visible photo in grid order (newest first) and the
// per-day groups the row layout is derived from. Rows are never stored: PhotoRowModel maps
// a row to (day, tile row) for the current column count in O(log days), so a resize only
// recomputes one offset per day.

#pragma once

#include <QByteArray>
#include <QDate>
#include <QDateTime>
#include <QHash>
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
        FieldCount,
    };

    QByteArray text; // the fields above in order, each followed by '\0'; empty until loaded
    qint64 captureEpochMs = 0;
    qint64 addedEpochMs = 0;
    int localDay = 0;
    int width = 0;
    int height = 0;
    quint8 flags = FlagNone;
    qint8 tzQuarterHours = 0; // the capture's UTC offset (modern zones are whole quarter hours); was padding
    quint16 durationSec = 0; // see LightAsset::durationSec; sits in what was tail padding

    bool isLoaded() const { return !text.isEmpty(); }
    std::string_view field(Field f) const;
    QString string(Field f) const;
    QString sourceId() const { return string(SourceId); }
    QString assetId() const { return string(AssetId); }
    QString compositeKey() const;
    // sourceId + '|' + assetId compared without building the key.
    bool hasKey(std::string_view sourceId, std::string_view assetId) const;

    int tzOffsetSec() const { return tzQuarterHours * 900; }
    void setTzOffsetSec(int sec) { tzQuarterHours = qint8(qBound(-127, qRound(sec / 900.0), 127)); }

    bool isFavorite() const { return (flags & FlagFavorite) != 0; }
    bool isVideo() const { return (flags & FlagVideo) != 0; }
    bool isLivePhoto() const { return (flags & FlagLivePhoto) != 0; }
    bool isEdited() const { return (flags & FlagEdited) != 0; }
    bool isShared() const { return (flags & FlagShared) != 0; }

    // Packs the text fields; strings are taken as UTF-8.
    static QByteArray packText(std::string_view sourceId, std::string_view assetId, std::string_view filename,
                               std::string_view thumbChecksum, std::string_view editedChecksum,
                               std::string_view originalChecksum);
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

// assets.media_kinds bits, one per sidebar media type (docs/architecture.md). The sidecar
// writes them (MEDIA_* in sync/src/chitra_sync/records.py); never renumber one.
enum MediaKind : int {
    MediaVideo = 1 << 0,
    MediaLive = 1 << 1,
    MediaPortrait = 1 << 2,
    MediaPanorama = 1 << 3,
    MediaTimelapse = 1 << 4,
    MediaSlomo = 1 << 5,
    MediaBurst = 1 << 6,
    MediaScreenshot = 1 << 7,
    MediaAnimated = 1 << 8,
};
constexpr int kMediaKindCount = 9;

// The view key of each media kind, in bit order; Backend::activeView uses these.
inline constexpr const char *kMediaKindViews[kMediaKindCount] = {
    "videos", "live", "portrait", "panoramas", "timelapse", "slomo", "bursts", "screenshots", "animated",
};

// The media_kinds bit a view shows, or 0 when the view isn't a media type.
inline int mediaKindForView(const QString &view) {
    for (int i = 0; i < kMediaKindCount; ++i) {
        if (view == QLatin1String(kMediaKindViews[i]))
            return 1 << i;
    }
    return 0;
}

// Recently Added holds photos added since the start of the day 30 days ago (Q28). A day
// boundary keeps the filter the same all day, so reloads stay incremental.
inline qint64 recentlyAddedSinceMs(const QDate &today) {
    return today.addDays(-30).startOfDay().toMSecsSinceEpoch();
}

// The photos a search found (#465), as the grid is to show them.
struct SearchHits {
    QByteArray keys = "[]"; // JSON: [["source_id", "asset_id"], ...], best first
    bool ranked = false;    // in that order and without days, not by date
};
using SearchHitsPtr = std::shared_ptr<const SearchHits>;

// The UI read filter (All/Favorites/media type/Recently Added/Edited/Recently Deleted/held
// deletions/Album, and source), within the library the user chose.
struct CatalogFilter {
    Library library = Library::Both;
    QString sourceId;
    bool favoritesOnly = false;
    int mediaKinds = 0; // non-zero: only assets with one of these MediaKind bits
    qint64 addedSinceMs = 0; // non-zero: only assets added at or after this time
    bool editedOnly = false;
    bool heldDeletionsOnly = false; // only what the mass-delete guard holds (F2.14)
    // Recently Deleted: the deleted photos iCloud still holds, instead of the live ones.
    bool deletedOnly = false;
    QString albumSourceId;
    QString albumId;
    // A search: only these photos, and only those taken on these days (local_day, 0: open-ended).
    SearchHitsPtr hits;
    int firstDay = 0;
    int lastDay = 0;

    bool isAlbum() const { return !albumId.isEmpty(); }
    // The library this view's photos are held to. Shared Albums belong to neither one, so
    // the choice doesn't reach into them. Nor into the review of held deletions: Apply takes
    // them all, so the user must see them all.
    Library viewLibrary() const {
        if (heldDeletionsOnly)
            return Library::Both;
        const QString &source = isAlbum() ? albumSourceId : sourceId;
        return source == QLatin1String("icloud_shared") ? Library::Both : library;
    }

    bool operator==(const CatalogFilter &o) const {
        return library == o.library && sourceId == o.sourceId && favoritesOnly == o.favoritesOnly
            && mediaKinds == o.mediaKinds && addedSinceMs == o.addedSinceMs
            && editedOnly == o.editedOnly && heldDeletionsOnly == o.heldDeletionsOnly
            && deletedOnly == o.deletedOnly
            && albumSourceId == o.albumSourceId && albumId == o.albumId
            && hits == o.hits && firstDay == o.firstDay && lastDay == o.lastDay;
    }
};

// Everything besides the grid rows that a catalog read refreshes, read on the loader
// thread so the GUI never queries SQLite for them.
struct CatalogCounts {
    bool hasSharedLibrary = false; // any Shared Library photo: the switcher is offered
    int wholeLibrary = 0;          // both libraries, whatever the filter's
    // The rest follow the filter's library.
    int all = 0;
    int favorites = 0;
    int newSince = 0;
    qint64 newestAddedMs = 0; // latest added time among the newSince photos
    int geo = 0;
    QVector<int> mediaKinds; // count in every view per MediaKind bit, in bit order
    int recent = 0;          // Recently Added
    int edited = 0;
    int deleted = 0;         // Recently Deleted
    // Read only for the Recently Deleted view: compositeKey -> iCloud's dateExpunged (ms),
    // for the photos that have one. The grid's LightAsset doesn't carry it.
    QHash<QString, qint64> deletedExpiry;
    QVector<SourceInfo> sources; // sidebar sources with live item counts
    QVector<NamedPerson> people; // everyone with a name, pets too; the same in every library
};

struct CatalogSnapshot {
    QVector<GridAsset> items; // size == total photos; entries at >= loaded are placeholders
    QVector<DayGroup> days;   // strictly decreasing localDay; a ranked snapshot is one group, of day 0
    bool ranked = false;      // items are in a search's order (complete from the start), not by date
    int loaded = 0;           // items[0, loaded) carry data (startup fills the rest in chunks)
    qint64 maxRowid = 0;      // assets.rowid high-water mark this snapshot was read at

    int size() const { return int(items.size()); }
    bool fullyLoaded() const { return loaded >= items.size(); }

    // Rebuilds days from items' localDay (items must already be grouped by day, unless ranked).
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
