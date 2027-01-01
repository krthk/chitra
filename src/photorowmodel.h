// Row model for 300,000+ photos by capture-local date. Rows are not stored: a row maps to (day, header or tile row) by
// binary search over the first row of every day. Changing the column count emits insert/remove at the tail plus
// dataChanged, never a reset, and catalog updates become row inserts/removes at the exact place they happen.

#pragma once

#include <QAbstractListModel>
#include <QDate>
#include <QHash>
#include <QVariantList>
#include <QVariantMap>
#include <QSet>
#include <QVector>

#include <optional>

#include "catalogsnapshot.h"
#include "types.h"

namespace chitra {

// Where an asset sat in grid order, so it can be found again by binary search after the
// snapshot changes (a hash from every key to its index would cost 300k strings).
struct AssetLocator {
    QString key; // sourceId|assetId
    int localDay = 0;
    qint64 captureEpochMs = 0;
    int belowAt = -1; // which of the photos below a search's own (CatalogSnapshot::ownCount()) it was

    bool isValid() const { return !key.isEmpty(); }
};

// What a grid tile shows of its photo. Every row on screen hands these out again on each
// refresh, so it holds only what a tile reads; a photo not loaded yet has just its index.
struct GridTile {
    Q_GADGET
    Q_PROPERTY(int flatIndex MEMBER flatIndex)
    Q_PROPERTY(QString compositeKey MEMBER compositeKey)
    Q_PROPERTY(QString thumbUrl MEMBER thumbUrl)
    Q_PROPERTY(QString durationText MEMBER durationText)
    Q_PROPERTY(QString uploadId MEMBER uploadId)
    Q_PROPERTY(int localDay MEMBER localDay)
    Q_PROPERTY(bool isFavorite MEMBER isFavorite)
    Q_PROPERTY(bool isVideo MEMBER isVideo)
    Q_PROPERTY(bool isLivePhoto MEMBER isLivePhoto)
    Q_PROPERTY(bool isNew MEMBER isNew)
    Q_PROPERTY(int burstCount MEMBER burstCount)
public:
    int flatIndex = -1;
    QString compositeKey;
    QString thumbUrl;
    QString durationText;
    QString uploadId;
    int localDay = 0;
    bool isFavorite = false;
    bool isVideo = false;
    bool isLivePhoto = false;
    bool isNew = false;
    int burstCount = 0; // the photos of the burst stack it is the top photo of, itself too; 0: not a stack
};

// The tile slots every grid row shares: one empty row per slot. A row's Repeater creates
// one tile per slot, so a column change inserts or removes only the slots that differ and
// keeps every other tile item (an integer Repeater model rebuilds them all).
class TileSlotModel : public QAbstractListModel {
    Q_OBJECT
public:
    using QAbstractListModel::QAbstractListModel;
    int rowCount(const QModelIndex &parent = QModelIndex()) const override { return parent.isValid() ? 0 : m_count; }
    QVariant data(const QModelIndex &, int) const override { return {}; }
    void setCount(int count);

private:
    int m_count = 0;
};

class PhotoRowModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int columns READ columns WRITE setColumns NOTIFY columnsChanged)
    Q_PROPERTY(QAbstractItemModel *tileSlots READ tileSlots CONSTANT)
    Q_PROPERTY(bool denseMode READ denseMode WRITE setDenseMode NOTIFY denseModeChanged)
    Q_PROPERTY(int totalAssets READ totalAssets NOTIFY assetsChanged)
    Q_PROPERTY(QVariantList dateBuckets READ dateBuckets NOTIFY assetsChanged)
    // Own signal, emitted only when the year/month counts or labels change: a column change
    // must not rebuild every timeline rail delegate.
    Q_PROPERTY(QVariantList yearBuckets READ yearBuckets NOTIFY yearBucketsChanged)
    Q_PROPERTY(qint64 newCutoffEpochMs READ newCutoffEpochMs WRITE setNewCutoffEpochMs NOTIFY assetsChanged)
    // These change only with the photos, never with the column count, unlike dateBuckets: bindings that decide whether the
    // timeline shows read them, as the buckets made its width feed back into itself through the column count.
    Q_PROPERTY(int monthBucketCount READ monthBucketCount NOTIFY bucketCountsChanged)
    Q_PROPERTY(int yearBucketCount READ yearBucketCount NOTIFY bucketCountsChanged)
    // The groups below a search's own photos, for the timeline's last stops, each {day, name, stop, title, count}: kBestDay
    // and the rest, "Best", "More", "Partial" or "Nearby", that as the stop says it, its heading and how many.
    Q_PROPERTY(QVariantList groupsBelow READ groupsBelow NOTIFY bucketCountsChanged)

public:
    enum Roles {
        IsHeaderRole = Qt::UserRole + 1,
        LocalDayRole,
        HeaderLabelRole,
        HeaderCountRole,
        RowStartIndexRole,
        RowTileCountRole,
        RowTilesRole,
    };

    struct GridRow {
        bool isHeader = false;
        int localDay = 0;
        int startIndex = 0;
        int count = 0;
        const CatalogSnapshot *snap = nullptr; // whose photos those are; null: no such row
    };

    explicit PhotoRowModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    int columns() const { return m_columns; }
    void setColumns(int cols);
    // At least `columns` slots: zooming in keeps the spare ones (hidden) so zooming back
    // out reuses their tiles, until trimTileSlots() drops them once the zoom has settled.
    QAbstractItemModel *tileSlots() { return &m_tileSlots; }
    Q_INVOKABLE void trimTileSlots() { m_tileSlots.setCount(m_columns); }

    bool denseMode() const { return dense(); }
    void setDenseMode(bool dense);

    int totalAssets() const { return m_snap ? m_snap->size() : 0; }
    // The photos are in a search's order: dense rows, whatever setDenseMode() says, and no dates.
    bool ranked() const { return m_snap && m_snap->ranked; }
    // Built on each call, with the rows the months start at now.
    QVariantList dateBuckets() const;
    QVariantList yearBuckets() const { return m_yearBuckets; }
    int monthBucketCount() const { return m_monthCount; }
    int yearBucketCount() const { return int(m_yearBuckets.size()); }
    QVariantList groupsBelow() const { return m_groupsBelow; }

    qint64 newCutoffEpochMs() const { return m_newCutoffEpochMs; }
    void setNewCutoffEpochMs(qint64 epochMs);

    // Snapshot API (Backend + CatalogLoader).
    SnapshotPtr snapshot() const { return m_snap; }
    // Replaces everything with a model reset (first load, other view or filter).
    void resetSnapshot(SnapshotPtr snap);
    // Moves to next; runs say which days differ (see dayRuns). With reset, or runs that
    // don't fit the current snapshot, falls back to a reset.
    void applyUpdate(SnapshotPtr next, const QVector<DayRun> &runs, bool reset = false);
    // Same photos as now in a newer snapshot (a reload that found nothing): no signals.
    void adoptEquivalentSnapshot(SnapshotPtr snap);
    // Startup fill: photos for items[from, from + chunk.size()) of a partly loaded snapshot.
    void fillLoaded(int from, const GridPhotos &chunk);
    int loadedCount() const { return m_snap ? m_snap->loaded : 0; }
    bool isLoaded(int flatIndex) const { return flatIndex >= 0 && flatIndex < loadedCount(); }

    // Convenience for tests and simple callers: diffs against the current snapshot.
    bool setAssets(const QVector<LightAsset> &assets);
    void reformatLabels();

    GridPhoto assetRef(int flatIndex) const { return m_snap->photo(flatIndex); }
    LightAsset assetDetail(int flatIndex) const;
    // The photos (composite keys) that show this value until the catalog has it; empty for none.
    void setFavoriteOverrides(const QSet<QString> &keys, bool value);
    bool favoriteValue(const QString &key, bool stored) const {
        return m_favoriteOverrides.contains(key) ? m_favoriteOverrideValue : stored;
    }
    // Those of BurstCounts that the view goes by; empty in one that shows every frame. False if they are as before.
    bool setBurstCounts(const QHash<QString, int> &counts);
    QString compositeKeyAt(int flatIndex) const;
    AssetLocator locatorAt(int flatIndex) const;
    // Binary search by the locator's grid position, then a linear scan if the photo moved.
    // moved = false leaves out that scan: for many photos that may be gone from a dated view.
    int findAsset(const AssetLocator &locator, bool moved = true) const;
    static int findAssetInSnapshot(const CatalogSnapshot &snap, const AssetLocator &locator, bool moved = true);
    // True once every photo at or before the locator's date has loaded, so findAsset's
    // answer is final (a startup or view switch fills the snapshot in chunks).
    bool isLoadedThrough(const AssetLocator &locator) const;
    // The photo at the locator's date or the next older one, using only the day skeleton
    // when that day hasn't loaded yet; -1 when the view is empty.
    int indexNear(const AssetLocator &locator) const;
    // Where a day's photos sit in the view, loaded or not; count is 0 when it has none.
    DayGroup dayGroup(int localDay) const;
    // The flat index of the nth photo of a day, loaded or not; -1 when the day has fewer.
    int indexInDay(int localDay, int n) const;
    // Go to date: the first photo in grid order of the oldest day on or after localDay
    // (yyyymmdd). When every dated photo is older, the newest one, and *earlier is set.
    // Undated photos never match; -1 when the view has no dated photo. Reads only the day
    // skeleton, so it answers before a startup load has finished.
    int indexOnOrAfterDay(int localDay, bool *earlier = nullptr) const;
    // The local_day of a photo from the day skeleton, loaded or not; 0 when out of range, the group's (kBestDay and the
    // rest) for one below a search's own.
    Q_INVOKABLE int localDayAt(int flatIndex) const;
    // Linear scan; prefer findAsset.
    Q_INVOKABLE int indexForKey(const QString &compositeKey) const;
    GridRow rowAt(int row) const;

    Q_INVOKABLE QVariantMap assetAt(int flatIndex) const;
    Q_INVOKABLE int burstCountAt(int flatIndex) const { return m_burstCounts.value(compositeKeyAt(flatIndex)); }
    Q_INVOKABLE int rowForAssetIndex(int flatIndex) const;
    Q_INVOKABLE int firstRowForYearMonth(int year, int month) const;
    Q_INVOKABLE int firstRowForYear(int year) const;
    // The heading of such a group, which come after all that have a day; -1: none.
    int headingRowBelow(int day) const;
    // The group that row is of, its heading too; 0: none.
    Q_INVOKABLE int groupBelowOfRow(int rowIndex) const { return std::min(0, rowAt(rowIndex).localDay); }
    // [ and ] among these groups, once adjacentYearMonth() has no month: the one next to the photo's; 0: none.
    Q_INVOKABLE int adjacentGroupBelow(int flatIndex, int step) const;
    // The first photo of that month (or year), or of the nearest one the view has; -1 when empty.
    int firstIndexForYearMonth(int year, int month) const;
    int firstIndexForYear(int year) const;
    // [ and ]: the month (yyyymm, 0 for undated photos) next to the photo's in grid order,
    // the one above for a negative step and below for a positive one; -1 at either end. The groups below a search's
    // own photos have no month: they come after the last.
    Q_INVOKABLE int adjacentYearMonth(int flatIndex, int step) const;
    Q_INVOKABLE int assetIndexAt(int row, int col) const;
    Q_INVOKABLE QString monthLabelForRow(int rowIndex) const;
    Q_INVOKABLE QString fullMonthLabel(int year, int month) const;
    // A day's heading ("Today", "15 March 2019"), cached; tiles name themselves with it.
    Q_INVOKABLE QString dayLabel(int localDay) const { return formatDayLabel(localDay); }
    Q_INVOKABLE int yearForRow(int rowIndex) const;
    Q_INVOKABLE int monthForRow(int rowIndex) const;
    Q_INVOKABLE int moveRowPreservingColumn(int currentFlatIndex, int deltaRows) const;

    // On-demand compressed view summaries (computed only when Years/Months view is active).
    // `looks` as pickYearHeroes() takes them. Without `heroes`, those of each card are left empty.
    QVariantList buildYearSummaries(const std::vector<PhotoLook> *looks = nullptr, bool heroes = true) const;
    QVariantList buildMonthSummaries(const std::vector<PhotoLook> *looks = nullptr, bool heroes = true) const;

signals:
    // Emitted when setColumns starts changing the layout (bench timing).
    void columnsAboutToChange();
    void columnsChanged();
    void denseModeChanged();
    void assetsChanged();
    void yearBucketsChanged();
    void bucketCountsChanged();

private:
    void refreshTiles();
    void notifyAssetsChanged(); // bucketCountsChanged (if due), then assetsChanged
    struct Layout {
        const CatalogSnapshot *snap = nullptr;
        const QVector<int> *firstRow = nullptr; // per day, plus the total at the end
    };
    struct Located {
        const CatalogSnapshot *snap = nullptr;
        int day = -1;
        int tile = -1; // -1: the day's header row
    };
    // Row structure while applyUpdate emits its signals: new days [0, newDay) followed by
    // old days [oldDay, end), so rowCount() and data() stay consistent between signals.
    struct Transition {
        bool active = false;
        SnapshotPtr oldSnap;
        QVector<int> oldFirstRow;
        int newDay = 0;
        int oldDay = 0;
    };

    bool dense() const { return m_denseMode || ranked(); }
    QVector<int> computeFirstRows(const CatalogSnapshot &snap, int cols) const;
    Located locate(int row) const;
    static Located locateIn(const Layout &layout, int row);
    int structuralRowCount() const;
    // The day the month's (or year's) first row starts with, else the nearest one's; -1 when empty.
    int dayForYearMonth(int year, int month) const;
    int dayForYear(int year) const;
    template <typename Distance> int closestDay(Distance distance) const;
    template <typename Change> void changeRows(int at, int oldRows, int newRows, Change change);
    int firstRowOfDay(int day) const;
    // How many days there are, without the groups below.
    int dayCount() const;
    QString sectionLabel(const CatalogSnapshot &snap, int localDay) const;
    // Whether there is a timeline for the groups below: beside days, or when a check made them of the ranking itself
    // (#994). Else a ranking has none, and they only have their headings.
    bool hasStopsBelow() const { return m_snap && !m_snap->below.isEmpty() && (!m_snap->ranked || m_snap->below.first().localDay > kPartialDay); }
    void applyDenseUpdate(SnapshotPtr next, int firstChangedDay);
    void rebuildBuckets();
    QString formatDayLabel(int localDay) const;
    QString formatMonthLabel(int year, int month) const;
    GridTile gridTile(const CatalogSnapshot &snap, int flatIndex) const;
    QVariantList gridTiles(const CatalogSnapshot &snap, int first, int count) const;
    // The pictures of a card: what assetAt() says of each, with "focusX" and "focusY" (0 to 1) to crop around.
    QVariantList heroMaps(const QVector<int> &flatIndices, const std::vector<PhotoLook> *looks) const;
    QVariantMap lightAssetToMap(const CatalogSnapshot &snap, int flatIndex, bool includeDateText = false) const;

    SnapshotPtr m_snap;
    QVector<int> m_firstRow; // m_snap's day offsets for m_columns; size days + 1
    Transition m_transition;
    int m_monthCount = 0;
    QVariantList m_yearBuckets;
    QVariantList m_groupsBelow;
    bool m_bucketCountsDirty = false;
    mutable QDate m_dayLabelCacheDate;
    mutable QHash<int, QString> m_dayLabelCache;
    mutable QHash<int, QString> m_monthLabelCache;
    mutable QHash<int, QString> m_fullMonthLabelCache;
    int m_columns = 5;
    TileSlotModel m_tileSlots;
    bool m_denseMode = false;
    qint64 m_newCutoffEpochMs = 0;
    // Only one write can be in flight. Keep its override outside the immutable snapshot.
    QSet<QString> m_favoriteOverrides;
    bool m_favoriteOverrideValue = false;
    QHash<QString, int> m_burstCounts;
};

} // namespace chitra
