// Immutable in-RAM catalog index shared by PhotoRowModel (GUI thread) and CatalogLoader (worker): one GridAsset per
// visible photo in grid order (newest first), and the per-day groups the row layout is derived from.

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
#include <type_traits>
#include <vector>

#include "photokeys.h"
#include "types.h"

namespace chitra {

// One photo as the grid needs it: 32 bytes of numbers. Its text lives in the GridText of the
// GridPhotos that holds it, so 300k photos are a few large blocks instead of 300k small ones, and
// copying them for the next snapshot is a memcpy.
struct GridAsset {
    GridAsset()
        : captureEpochMs(0), addedEpochMs(0), arena(0), source(0), textOffset(0), localDay(0), width(0), height(0),
          durationSec(0), flags(FlagNone), tzQuarterHours(0) {}

    static constexpr int kMaxArenas = (1 << 13) - 1;
    static constexpr int kMaxSources = 1 << 8;

    qint64 captureEpochMs;
    // Exact, because "new since" compares it with the catalog's milliseconds. Set with setAddedEpochMs().
    qint64 addedEpochMs : 43;
    quint64 arena : 13; // GridText's arenas, from 1; 0: not loaded yet
    quint64 source : 8; // GridText's sources
    quint32 textOffset;
    int localDay;
    quint16 width; // set with setSize()
    quint16 height;
    quint16 durationSec; // see LightAsset::durationSec
    quint8 flags;        // AssetFlag, with the two that only the grid keeps
    qint8 tzQuarterHours; // the capture's UTC offset (modern zones are whole quarter hours)

    bool isLoaded() const { return arena != 0; }

    // Times before 1970 or after 2109 are held to those years.
    void setAddedEpochMs(qint64 ms) { addedEpochMs = qBound<qint64>(0, ms, (qint64(1) << 42) - 1); }
    // An image with a side past 65,535 pixels keeps its shape at a smaller size.
    void setSize(int w, int h);
    int tzOffsetSec() const { return tzQuarterHours * 900; }
    void setTzOffsetSec(int sec) { tzQuarterHours = qint8(qBound(-127, qRound(sec / 900.0), 127)); }

    bool isFavorite() const { return (flags & FlagFavorite) != 0; }
    bool isVideo() const { return (flags & FlagVideo) != 0; }
    bool isLivePhoto() const { return (flags & FlagLivePhoto) != 0; }
    bool isEdited() const { return (flags & FlagEdited) != 0; }
    bool isShared() const { return (flags & FlagShared) != 0; }
};
static_assert(std::is_trivially_copyable_v<GridAsset> && sizeof(GridAsset) == 32);

// A photo on its way into GridPhotos: its numbers, and its text wherever the reader has it.
// editedChecksum is hashed into GridPhotos::editedHash for change detection, never kept in RAM.
struct GridAssetRow {
    GridAsset asset;
    std::string_view sourceId;
    std::string_view assetId;
    std::string_view filename;
    std::string_view thumbChecksum;
    std::string_view editedChecksum = {};
};

// The text of many photos, in blocks (arenas) that hold each photo's fields one after the other,
// each followed by '\0'. Copies share the arenas, and adding to a copy leaves the original as it
// was: at most its last, partly filled arena is copied.
class GridText {
public:
    enum Field { AssetId, Filename, ThumbChecksum, FieldCount };

    // A photo's text goes to the last arena until that one is this big.
    static constexpr qsizetype kArenaBytes = 4 * 1024 * 1024;

    // Stores row's text, and returns its numbers with the place of that text.
    GridAsset add(const GridAssetRow &row);
    // The next photo starts an arena, so the present ones stay shared with copies made now.
    void startArena();
    // Gives back what the last arena reserved to grow. Call after adding the last photo.
    void squeeze();

    std::string_view field(const GridAsset &a, Field f) const;
    std::string_view source(const GridAsset &a) const;
    // Whether a's text is the same as b's, which is in other.
    bool same(const GridAsset &a, const GridText &other, const GridAsset &b) const;

    const QVector<QByteArray> &arenas() const { return m_arenas; }

private:
    std::string_view from(const GridAsset &a) const; // a's text and whatever follows it in its arena

    QVector<QByteArray> m_arenas;
    QVector<QByteArray> m_sources; // "icloud", "icloud_shared", "upload"
    bool m_startArena = false;
};

// One photo together with its text. Valid as long as the GridText is, and unchanged.
class GridPhoto : public GridAsset {
public:
    GridPhoto(const GridAsset &a, const GridText &text) : GridAsset(a), m_text(&text) {}

    std::string_view field(GridText::Field f) const { return m_text->field(*this, f); }
    QString string(GridText::Field f) const;
    std::string_view source() const { return m_text->source(*this); }
    QString sourceId() const;
    QString assetId() const { return string(GridText::AssetId); }
    QString compositeKey() const;
    // sourceId + '|' + assetId compared without building the key.
    bool hasKey(std::string_view sourceId, std::string_view assetId) const {
        return field(GridText::AssetId) == assetId && source() == sourceId;
    }
    GridAssetRow row() const; // its views are into the GridText
    LightAsset toLightAsset() const;

    bool operator==(const GridPhoto &o) const;
    bool operator!=(const GridPhoto &o) const { return !(*this == o); }

private:
    const GridText *m_text;
};

// True when a sorts before b in grid order: local_day DESC, capture_epoch_ms DESC, asset_id DESC
// (asset_id compared bytewise, as SQLite's BINARY collation does).
bool gridOrderBefore(const GridPhoto &a, const GridPhoto &b);

// Photos and their text. Copying shares both.
struct GridPhotos {
    QVector<GridAsset> items;
    GridText text;
    // Order-independent hash of non-empty edited_checksums so verify detects edit-only updates
    // without keeping checksum strings in RAM (#537).
    quint64 editedHash = 0;
    bool editedHashValid = true; // false for snapshots cut from another in memory, which never read edited_checksum

    int size() const { return int(items.size()); }
    bool isEmpty() const { return items.isEmpty(); }
    GridPhoto photo(int i) const { return GridPhoto(items.at(i), text); }
    void noteEditedChecksum(const GridAssetRow &row);
    void add(const GridAssetRow &row);
    void add(const LightAsset &a); // without the flags only the grid keeps
};

// DayGroup::localDay of the groups below a search's own photos. They come after every day, also after 0, the photos without
// a date, and in this order: the two that a checked ranking is made of (#994), which has no photos of its own, those that
// match the words only in part (#992), and those taken around a town (#894).
constexpr int kBestDay = -1;
constexpr int kMoreDay = -2;
constexpr int kPartialDay = -3;
constexpr int kNearbyDay = -4;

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
    PhotoKeys keys;      // best first, or newest first
    bool ranked = false; // in that order and without days, not by date
    // Below them, each under a heading of its own, by decreasing day (kBestDay and the rest). None has groups itself.
    struct Group {
        int day = 0;
        std::shared_ptr<const SearchHits> hits;
    };
    std::vector<Group> below;
    QString nearbyTown; // of kNearbyDay's heading; empty: there are several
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
    // The Bursts view, or a search for bursts, of some days or of any: one tile for each, whose stack has all its frames,
    // also the favorites and picked ones that have tiles of their own elsewhere. A search for anything more finds photos.
    bool isBursts() const {
        return mediaKinds == MediaBurst && !favoritesOnly && !hits && !editedOnly && !deletedOnly && !heldDeletionsOnly && !isAlbum();
    }
    // Every frame of a burst has a tile of its own here, also those folded under its top photo elsewhere
    // (assets.is_hidden = 2): these views are lists the user made or has to check.
    bool showsFolded() const { return isAlbum() || deletedOnly || heldDeletionsOnly; }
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

// How many photos are in the stack of each burst that has more than one, by the compositeKey of its top photo
// (CatalogDb::loadBurstCounts).
struct BurstCounts {
    QHash<QString, int> folded; // the top photo and the frames folded under it
    QHash<QString, int> whole;  // and those with tiles of their own: what its tile in Bursts stands for

    bool operator==(const BurstCounts &o) const { return folded == o.folded && whole == o.whole; }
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
    BurstCounts burstCounts; // in every library
    QVector<SourceInfo> sources; // sidebar sources with live item counts
    QVector<NamedPerson> people; // everyone with a name, pets too; the same in every library
};

// items' size is the total of photos; those at >= loaded are placeholders.
struct CatalogSnapshot : GridPhotos {
    // Strictly decreasing localDay; a ranked snapshot is one group, of day 0. After either come `below`, whatever days their
    // photos were taken on.
    QVector<DayGroup> days;
    bool ranked = false;      // items are in a search's order (complete from the start), not by date
    int loaded = 0;           // items[0, loaded) carry data (startup fills the rest in chunks)
    qint64 maxRowid = 0;      // assets.rowid high-water mark this snapshot was read at
    // The catalog's revision (CatalogDb::revision()) when its rows were read, 0: not known. While the catalog is still
    // there, none of its photos' edits changed, though a snapshot cut from another can't know their hash (#864).
    qint64 revision = 0;

    QVector<DayGroup> below;  // the groups of SearchHits::below that have photos
    QString nearbyTown;       // SearchHits::nearbyTown
    QVector<int> belowByDate; // the indices of their photos in grid order, to find one by when it was taken

    bool fullyLoaded() const { return loaded >= items.size(); }
    // How many photos come before those: all, mostly. And how many of `days` do.
    int ownCount() const { return below.isEmpty() ? size() : below.first().first; }
    int ownDayCount() const { return int(days.size() - below.size()); }

    // The photos added from here on are of this group, after those of the groups before it.
    void beginBelow(int day) { below.push_back({day, size(), 0}); }
    // Rebuilds days from items' localDay (items must already be grouped by day, unless ranked) and where the groups below
    // begin, with belowByDate. Groups without a photo are dropped.
    void rebuildDays();
    // Days from (localDay, count) pairs in grid order; items are sized to the total.
    void setSkeleton(const QVector<QPair<int, int>> &dayCounts);
    // Index of the day containing asset index i (binary search), or -1.
    int dayOfAsset(int i) const;
    // True when days are strictly decreasing, which run diffing relies on.
    bool daysMonotonic() const;
};

using SnapshotPtr = std::shared_ptr<CatalogSnapshot>;

// A new snapshot, empty or a copy. Whoever drops the last reference to it on the GUI thread doesn't
// free it there: unmapping a large library's memory takes milliseconds, so a worker does that.
SnapshotPtr makeSnapshot(const CatalogSnapshot &from = {});
// Tests: called on the thread that is about to free a snapshot made by makeSnapshot().
void setSnapshotFreedHook(void (*hook)());

// A stretch of days replaced between two snapshots: old days [oldBegin, oldEnd) become new
// days [newBegin, newEnd). Days between runs are identical in both snapshots.
struct DayRun {
    int oldBegin = 0;
    int oldEnd = 0;
    int newBegin = 0;
    int newEnd = 0;
};

// Days (by localDay) whose photos differ between the snapshots, or that exist in only one.
// If membershipChanged is given, sets whether any photo was added, removed, or moved days/slots.
QSet<int> changedDays(const CatalogSnapshot &oldSnap, const CatalogSnapshot &newSnap,
                      bool *membershipChanged = nullptr);
// Groups the touched days into runs. Both snapshots' days must be monotonic.
QVector<DayRun> dayRuns(const QVector<DayGroup> &oldDays, const QVector<DayGroup> &newDays, const QSet<int> &touched);
// base plus newly inserted photos (any order), as a new snapshot that shares base's text. Days
// that received photos are added to touched.
SnapshotPtr mergeInserted(const CatalogSnapshot &base, GridPhotos inserted, QSet<int> *touched);
// Photos of `source` taken on days in [firstDay, lastDay] (0: open-ended; when lastDay > 0,
// undated photos with localDay <= 0 are excluded, matching CatalogDb::viewFilterSql).
// Shares source's GridText arenas without copying strings. Requires source.daysMonotonic().
SnapshotPtr sliceDays(const CatalogSnapshot &source, int firstDay, int lastDay);
// The photos of `hits` in `library`, a whole library's snapshot in grid order, taken on days in [firstDay, lastDay] as
// sliceDays() takes them, in library's order, then the groups below in theirs, and sharing its text: what CatalogLoader
// reads for a search that isn't ranked, or has only groups below, while library is the catalog's (#862). Null when
// library lacks one of the hits, which only the catalog has then, or isn't fully loaded.
SnapshotPtr pickHits(const CatalogSnapshot &library, const SearchHits &hits, int firstDay, int lastDay);

} // namespace chitra
