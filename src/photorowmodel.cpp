#include "photorowmodel.h"

#include "heropicker.h"
#include "translator.h"

#include <QDate>
#include <QDateTime>
#include <QLocale>
#include <QUrl>

#include <algorithm>
#include <cstdlib>
#include <iterator>

namespace chitra {

namespace {

const QVector<int> kNoRows{0};

// What a dense row can change without nearby photos: it is never a header, so it has no label. (Under day headers
// the same row can turn from a header into tiles, which changes every role.)
const QList<int> kDenseRowRoles{PhotoRowModel::LocalDayRole, PhotoRowModel::HeaderCountRole,
                                PhotoRowModel::RowStartIndexRole, PhotoRowModel::RowTileCountRole,
                                PhotoRowModel::RowTilesRole};

// Dense rows: the photos of a view one after the other, and for a search with nearby photos its own, a heading, and
// those from a row of their own.
int rowsOf(int photos, int columns) {
    return (photos + columns - 1) / columns;
}

int denseHeadingRow(const CatalogSnapshot &snap, int columns) { // -1: none
    return snap.nearbyFrom < 0 ? -1 : rowsOf(snap.nearbyFrom, columns);
}

int denseRowCount(const CatalogSnapshot &snap, int columns) {
    const int own = rowsOf(snap.ownCount(), columns);
    return snap.nearbyFrom < 0 ? own : own + 1 + rowsOf(snap.size() - snap.nearbyFrom, columns);
}

int denseRowOf(const CatalogSnapshot &snap, int flatIndex, int columns) {
    return flatIndex < snap.ownCount() || snap.nearbyFrom < 0 ? flatIndex / columns
        : denseHeadingRow(snap, columns) + 1 + (flatIndex - snap.nearbyFrom) / columns;
}

bool splitKey(const QString &compositeKey, QByteArray *sourceId, QByteArray *assetId) {
    const int bar = int(compositeKey.indexOf(QLatin1Char('|')));
    if (bar < 0)
        return false;
    *sourceId = compositeKey.left(bar).toUtf8();
    *assetId = compositeKey.mid(bar + 1).toUtf8();
    return true;
}

std::string_view view(const QByteArray &b) {
    return std::string_view(b.constData(), size_t(b.size()));
}

} // namespace

PhotoRowModel::PhotoRowModel(QObject *parent) : QAbstractListModel(parent), m_firstRow(kNoRows) {
    m_tileSlots.setCount(m_columns);
}

QVector<int> PhotoRowModel::computeFirstRows(const CatalogSnapshot &snap, int cols) const {
    QVector<int> out;
    out.resize(snap.days.size() + 1);
    int row = 0;
    for (int d = 0; d < snap.days.size(); ++d) {
        out[d] = row;
        row += 1 + (snap.days[d].count + cols - 1) / cols;
    }
    out[snap.days.size()] = row;
    return out;
}

int PhotoRowModel::structuralRowCount() const {
    if (dense())
        return m_snap ? denseRowCount(*m_snap, m_columns) : 0;
    if (!m_transition.active)
        return m_firstRow.last();
    const auto &oldRows = m_transition.oldFirstRow;
    return m_firstRow[m_transition.newDay] + (oldRows.last() - oldRows[m_transition.oldDay]);
}

PhotoRowModel::Located PhotoRowModel::locateIn(const Layout &layout, int row) {
    Located out;
    const QVector<int> &fr = *layout.firstRow;
    if (!layout.snap || row < 0 || row >= fr.last() || fr.size() < 2)
        return out;
    auto it = std::upper_bound(fr.cbegin(), fr.cend() - 1, row);
    out.snap = layout.snap;
    out.day = int(it - fr.cbegin()) - 1;
    out.tile = row - fr[out.day] - 1;
    return out;
}

PhotoRowModel::Located PhotoRowModel::locate(int row) const {
    if (!m_transition.active)
        return locateIn(Layout{m_snap.get(), &m_firstRow}, row);
    const int newPrefix = m_firstRow[m_transition.newDay];
    if (row < newPrefix)
        return locateIn(Layout{m_snap.get(), &m_firstRow}, row);
    const int oldRow = row - newPrefix + m_transition.oldFirstRow[m_transition.oldDay];
    return locateIn(Layout{m_transition.oldSnap.get(), &m_transition.oldFirstRow}, oldRow);
}

PhotoRowModel::GridRow PhotoRowModel::rowAt(int row) const {
    GridRow out;
    if (dense()) {
        if (!m_snap || row < 0 || row >= structuralRowCount())
            return out;
        const int heading = denseHeadingRow(*m_snap, m_columns);
        const bool nearby = heading >= 0 && row > heading;
        out.isHeader = row == heading;
        const int start = out.isHeader ? m_snap->nearbyFrom : nearby ? m_snap->nearbyFrom + (row - heading - 1) * m_columns : row * m_columns;
        const int count = out.isHeader ? m_snap->size() - start : qMin(m_columns, (nearby ? m_snap->size() : m_snap->ownCount()) - start);
        const int d = m_snap->dayOfAsset(start);
        out.localDay = d >= 0 ? m_snap->days[d].localDay : 0;
        out.startIndex = start;
        out.count = count;
        return out;
    }
    const Located loc = locate(row);
    if (!loc.snap)
        return out;
    const DayGroup &day = loc.snap->days[loc.day];
    out.localDay = day.localDay;
    if (loc.tile < 0) {
        out.isHeader = true;
        out.startIndex = day.first;
        out.count = day.count;
    } else {
        const int offset = loc.tile * m_columns;
        out.startIndex = day.first + offset;
        out.count = qMin(m_columns, day.count - offset);
    }
    return out;
}

int PhotoRowModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : structuralRowCount();
}

QVariant PhotoRowModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= structuralRowCount())
        return {};
    if (dense()) {
        if (!m_snap)
            return {};
        const GridRow r = rowAt(index.row());
        switch (role) {
        case IsHeaderRole:      return r.isHeader;
        case LocalDayRole:      return r.localDay;
        case HeaderLabelRole:   return r.isHeader ? sectionLabel(*m_snap, m_snap->days.last()) : QString();
        case HeaderCountRole:   return r.count;
        case RowStartIndexRole: return r.startIndex;
        case RowTileCountRole:  return r.count;
        case RowTilesRole:      return r.isHeader ? QVariantList{} : gridTiles(*m_snap, r.startIndex, r.count);
        default:
            return {};
        }
    }
    const Located loc = locate(index.row());
    if (!loc.snap)
        return {};
    const DayGroup &day = loc.snap->days[loc.day];
    const bool header = loc.tile < 0;
    const int start = header ? day.first : day.first + loc.tile * m_columns;
    const int count = header ? day.count : qMin(m_columns, day.count - loc.tile * m_columns);

    switch (role) {
    case IsHeaderRole:      return header;
    case LocalDayRole:      return day.localDay;
    case HeaderLabelRole:   return header ? sectionLabel(*loc.snap, day) : QString();
    case HeaderCountRole:   return count;
    case RowStartIndexRole: return start;
    case RowTileCountRole:  return count;
    case RowTilesRole:      return header ? QVariantList{} : gridTiles(*loc.snap, start, count);
    default:
        return {};
    }
}

QHash<int, QByteArray> PhotoRowModel::roleNames() const {
    return {
        {IsHeaderRole,      "isHeader"},
        {LocalDayRole,      "localDay"},
        {HeaderLabelRole,   "headerLabel"},
        {HeaderCountRole,   "headerCount"},
        {RowStartIndexRole, "rowStartIndex"},
        {RowTileCountRole,  "rowTileCount"},
        {RowTilesRole,      "rowTiles"},
    };
}

void TileSlotModel::setCount(int count) {
    count = qMax(0, count);
    if (count > m_count) {
        beginInsertRows(QModelIndex(), m_count, count - 1);
        m_count = count;
        endInsertRows();
    } else if (count < m_count) {
        beginRemoveRows(QModelIndex(), count, m_count - 1);
        m_count = count;
        endRemoveRows();
    }
}

void PhotoRowModel::setColumns(int cols) {
    const int clamped = qBound(1, cols, 24);
    if (m_columns == clamped)
        return;
    emit columnsAboutToChange();
    if (clamped > m_tileSlots.rowCount())
        m_tileSlots.setCount(clamped);
    if (!m_snap || m_snap->days.isEmpty()) {
        m_columns = clamped;
        if (m_snap)
            m_firstRow = computeFirstRows(*m_snap, m_columns);
        emit columnsChanged();
        return;
    }

    if (dense()) {
        const int oldCount = structuralRowCount();
        const int newCount = denseRowCount(*m_snap, clamped);
        QVector<int> next = computeFirstRows(*m_snap, clamped);
        if (newCount > oldCount) {
            beginInsertRows(QModelIndex(), oldCount, newCount - 1);
            m_columns = clamped;
            m_firstRow = std::move(next);
            endInsertRows();
        } else if (newCount < oldCount) {
            beginRemoveRows(QModelIndex(), newCount, oldCount - 1);
            m_columns = clamped;
            m_firstRow = std::move(next);
            endRemoveRows();
        } else {
            m_columns = clamped;
            m_firstRow = std::move(next);
        }
        const int kept = qMin(oldCount, newCount);
        if (kept > 0)
            emit dataChanged(index(0), index(kept - 1), m_snap->nearbyFrom < 0 ? kDenseRowRoles : QList<int>());
        emit columnsChanged();
        notifyAssetsChanged();
        return;
    }

    // Same photos, same days: only the number of tile rows per day changes. The rows keep
    // their delegates (no reset), the tail grows or shrinks, and every row's data changes.
    const int oldCount = m_firstRow.last();
    QVector<int> next = computeFirstRows(*m_snap, clamped);
    const int newCount = next.last();
    if (newCount > oldCount) {
        beginInsertRows(QModelIndex(), oldCount, newCount - 1);
        m_columns = clamped;
        m_firstRow = std::move(next);
        endInsertRows();
    } else if (newCount < oldCount) {
        beginRemoveRows(QModelIndex(), newCount, oldCount - 1);
        m_columns = clamped;
        m_firstRow = std::move(next);
        endRemoveRows();
    } else {
        m_columns = clamped;
        m_firstRow = std::move(next);
    }
    const int kept = qMin(oldCount, newCount);
    if (kept > 0)
        emit dataChanged(index(0), index(kept - 1));
    emit columnsChanged();
    notifyAssetsChanged();
}

void PhotoRowModel::setDenseMode(bool dense) {
    if (m_denseMode == dense)
        return;
    if (ranked()) { // laid out dense either way: this is for the photos that come after
        m_denseMode = dense;
        return;
    }
    beginResetModel();
    m_transition = Transition();
    m_denseMode = dense;
    endResetModel();
    emit denseModeChanged();
    notifyAssetsChanged();
}

void PhotoRowModel::setNewCutoffEpochMs(qint64 epochMs) {
    if (m_newCutoffEpochMs == epochMs)
        return;
    m_newCutoffEpochMs = epochMs;
    const int rows = rowCount();
    if (rows > 0)
        emit dataChanged(index(0), index(rows - 1), {RowTilesRole});
    notifyAssetsChanged();
}

void PhotoRowModel::resetSnapshot(SnapshotPtr snap) {
    const bool wasDense = dense();
    beginResetModel();
    m_transition = Transition();
    m_snap = std::move(snap);
    m_firstRow = m_snap ? computeFirstRows(*m_snap, m_columns) : kNoRows;
    endResetModel();
    rebuildBuckets();
    if (dense() != wasDense)
        emit denseModeChanged();
    notifyAssetsChanged();
}

void PhotoRowModel::applyUpdate(SnapshotPtr next, const QVector<DayRun> &runs, bool reset) {
    if (!next)
        return;
    const bool emptyEitherSide = !m_snap || m_snap->items.isEmpty() || next->items.isEmpty();
    bool runsFit = !runs.isEmpty();
    if (runsFit && m_snap) {
        int prevOld = 0, prevNew = 0;
        for (const DayRun &r : runs) {
            if (r.oldBegin < prevOld || r.newBegin < prevNew || r.oldEnd < r.oldBegin || r.newEnd < r.newBegin
                || r.oldEnd > m_snap->days.size() || r.newEnd > next->days.size()
                || (r.oldBegin - prevOld) != (r.newBegin - prevNew)) {
                runsFit = false;
                break;
            }
            prevOld = r.oldEnd;
            prevNew = r.newEnd;
        }
        runsFit = runsFit && (m_snap->days.size() - prevOld) == (next->days.size() - prevNew);
    }
    if (reset || emptyEitherSide || !runsFit) {
        resetSnapshot(std::move(next));
        return;
    }

    if (dense()) {
        applyDenseUpdate(std::move(next), runs.first().newBegin);
        return;
    }

    m_transition.active = true;
    m_transition.oldFirstRow = m_firstRow;
    m_transition.oldSnap = std::move(m_snap);
    m_transition.newDay = 0;
    m_transition.oldDay = 0;
    m_snap = std::move(next);
    m_firstRow = computeFirstRows(*m_snap, m_columns);

    int firstChanged = -1;
    for (const DayRun &run : runs) {
        // Days before the run are the same in both snapshots, so moving the boundary over
        // them changes no row.
        m_transition.newDay = run.newBegin;
        m_transition.oldDay = run.oldBegin;
        const int start = m_firstRow[run.newBegin];
        const int oldRows = m_transition.oldFirstRow[run.oldEnd] - m_transition.oldFirstRow[run.oldBegin];
        const int newRows = m_firstRow[run.newEnd] - m_firstRow[run.newBegin];
        if (firstChanged < 0)
            firstChanged = start;
        if (newRows > oldRows) {
            beginInsertRows(QModelIndex(), start + oldRows, start + newRows - 1);
            m_transition.newDay = run.newEnd;
            m_transition.oldDay = run.oldEnd;
            endInsertRows();
        } else if (newRows < oldRows) {
            beginRemoveRows(QModelIndex(), start + newRows, start + oldRows - 1);
            m_transition.newDay = run.newEnd;
            m_transition.oldDay = run.oldEnd;
            endRemoveRows();
        } else {
            m_transition.newDay = run.newEnd;
            m_transition.oldDay = run.oldEnd;
        }
    }
    m_transition = Transition();

    // Photos inside changed days moved between rows, and every later row's flat indices
    // shifted: refresh from the first changed row down. Only instantiated delegates read it.
    const int rows = rowCount();
    if (firstChanged >= 0 && firstChanged < rows)
        emit dataChanged(index(firstChanged), index(rows - 1));
    rebuildBuckets();
    notifyAssetsChanged();
}

// Dense rows run across days, so one photo more or less shifts every later tile. The rows are
// added or removed at the first photo that differs: the view keeps its place (a reset would
// send it to the top), and the rows above that photo don't move.
void PhotoRowModel::applyDenseUpdate(SnapshotPtr next, int firstChangedDay) {
    int first = firstChangedDay < next->days.size() ? next->days[firstChangedDay].first : next->size();
    const int common = qMin(m_snap->size(), next->size());
    while (first < common && m_snap->photo(first) == next->photo(first))
        ++first;
    int firstRow = 0;
    if (m_snap->nearbyFrom == next->nearbyFrom) {
        firstRow = denseRowOf(*next, first, m_columns);
    } else { // the heading moves, and the last row above it may be another
        first = std::min({first, m_snap->ownCount(), next->ownCount()});
        firstRow = first / m_columns;
    }
    // The heading above them says how many there are.
    const bool recounted = next->nearbyFrom >= 0 && next->size() != m_snap->size();
    const QList<int> roles = m_snap->nearbyFrom < 0 && next->nearbyFrom < 0 ? kDenseRowRoles : QList<int>();
    const int oldCount = structuralRowCount();
    const int newCount = denseRowCount(*next, m_columns);
    const auto adopt = [&] {
        m_snap = std::move(next);
        m_firstRow = computeFirstRows(*m_snap, m_columns);
    };
    if (newCount > oldCount) {
        beginInsertRows(QModelIndex(), firstRow, firstRow + newCount - oldCount - 1);
        adopt();
        endInsertRows();
    } else if (newCount < oldCount) {
        beginRemoveRows(QModelIndex(), firstRow, firstRow + oldCount - newCount - 1);
        adopt();
        endRemoveRows();
    } else {
        adopt();
    }
    if (recounted)
        firstRow = std::min(firstRow, denseHeadingRow(*m_snap, m_columns));
    if (firstRow < newCount)
        emit dataChanged(index(firstRow), index(newCount - 1), roles);
    rebuildBuckets();
    notifyAssetsChanged();
}

void PhotoRowModel::adoptEquivalentSnapshot(SnapshotPtr snap) {
    if (!snap)
        return;
    if (!m_snap || m_snap->size() != snap->size() || m_snap->days.size() != snap->days.size()) {
        resetSnapshot(std::move(snap));
        return;
    }
    m_snap = std::move(snap);
}

void PhotoRowModel::fillLoaded(int from, const GridPhotos &chunk) {
    if (!m_snap || chunk.isEmpty() || from < 0 || from + chunk.size() > m_snap->size())
        return;
    const int end = from + chunk.size();
    std::copy(chunk.items.cbegin(), chunk.items.cend(), m_snap->items.begin() + from);
    m_snap->text = chunk.text;
    m_snap->editedHash ^= chunk.editedHash;
    m_snap->editedHashValid = m_snap->editedHashValid && chunk.editedHashValid;
    m_snap->loaded = qMax(m_snap->loaded, end);
    const int firstRow = qMax(0, rowForAssetIndex(from) - 1);
    const int lastRow = rowForAssetIndex(end - 1);
    if (lastRow >= firstRow)
        emit dataChanged(index(firstRow), index(lastRow), {RowTilesRole});
}

bool PhotoRowModel::setAssets(const QVector<LightAsset> &assets) {
    SnapshotPtr next = makeSnapshot();
    next->items.reserve(assets.size());
    for (const LightAsset &a : assets)
        next->add(a);
    next->loaded = next->size();
    next->rebuildDays();
    if (m_snap) {
        next->maxRowid = m_snap->maxRowid;
        const auto same = [&](int i) { return m_snap->photo(i) == next->photo(i); };
        int i = 0;
        while (i < next->size() && m_snap->size() == next->size() && same(i))
            ++i;
        if (i == m_snap->size() && i == next->size())
            return false;
    } else if (next->items.isEmpty()) {
        return false;
    }
    if (!m_snap || m_snap->items.isEmpty() || next->items.isEmpty()
        || !m_snap->daysMonotonic() || !next->daysMonotonic()) {
        resetSnapshot(std::move(next));
        return true;
    }
    const QVector<DayRun> runs = dayRuns(m_snap->days, next->days, changedDays(*m_snap, *next));
    applyUpdate(std::move(next), runs, runs.size() > 256);
    return true;
}

void PhotoRowModel::reformatLabels() {
    m_dayLabelCache.clear();
    m_monthLabelCache.clear();
    m_fullMonthLabelCache.clear();
    m_dayLabelCacheDate = QDate();
    const int rows = rowCount();
    if (rows == 0)
        return;
    emit dataChanged(index(0), index(rows - 1));
    rebuildBuckets();
    notifyAssetsChanged();
}

LightAsset PhotoRowModel::assetDetail(int flatIndex) const {
    if (!m_snap || flatIndex < 0 || flatIndex >= m_snap->items.size())
        return {};
    LightAsset asset = m_snap->photo(flatIndex).toLightAsset();
    if (!m_favoriteOverrides.isEmpty()) {
        if (favoriteValue(asset.compositeKey(), asset.isFavorite()))
            asset.flags |= FlagFavorite;
        else
            asset.flags &= ~FlagFavorite;
    }
    return asset;
}

void PhotoRowModel::setFavoriteOverrides(const QSet<QString> &keys, bool value) {
    if (keys.isEmpty() && m_favoriteOverrides.isEmpty())
        return;
    m_favoriteOverrides = keys;
    m_favoriteOverrideValue = value;
    // Only the rows on screen read their tiles again: cheaper than finding the photos' rows.
    if (rowCount() > 0)
        emit dataChanged(index(0, 0), index(rowCount() - 1, 0), {RowTilesRole});
}

QString PhotoRowModel::compositeKeyAt(int flatIndex) const {
    if (!isLoaded(flatIndex))
        return {};
    return m_snap->photo(flatIndex).compositeKey();
}

AssetLocator PhotoRowModel::locatorAt(int flatIndex) const {
    if (!isLoaded(flatIndex))
        return {};
    const GridPhoto a = m_snap->photo(flatIndex);
    return AssetLocator{a.compositeKey(), a.localDay, a.captureEpochMs, m_snap->nearbyFrom < 0 ? -1 : std::max(-1, flatIndex - m_snap->nearbyFrom)};
}

int PhotoRowModel::findAsset(const AssetLocator &locator, bool moved) const {
    return m_snap ? findAssetInSnapshot(*m_snap, locator, moved) : -1;
}

int PhotoRowModel::findAssetInSnapshot(const CatalogSnapshot &snap, const AssetLocator &locator, bool moved) {
    QByteArray src, id;
    if (!locator.isValid() || !splitKey(locator.key, &src, &id))
        return -1;
    const auto &items = snap.items;
    const auto begin = items.cbegin();
    const auto end = items.cbegin() + std::min(snap.loaded, snap.ownCount());
    const auto before = [](const GridAsset &a, const AssetLocator &l) {
        return a.localDay != l.localDay ? a.localDay > l.localDay : a.captureEpochMs > l.captureEpochMs;
    };
    const auto isIt = [&](int i) { return snap.photo(i).hasKey(view(src), view(id)); };
    // Grid order is (localDay DESC, captureEpochMs DESC, ...): find the first photo at the
    // locator's position, then check the few that share it. A search's order has no such place.
    auto it = snap.ranked ? end : std::lower_bound(begin, end, locator, before);
    for (; it != end && it->localDay == locator.localDay && it->captureEpochMs == locator.captureEpochMs; ++it) {
        if (isIt(int(it - begin)))
            return int(it - begin);
    }
    // Nearby photos have such a place in an order of their own.
    const auto &byDate = snap.nearbyByDate;
    auto near = std::lower_bound(byDate.cbegin(), byDate.cend(), locator, [&](int i, const AssetLocator &l) { return before(items.at(i), l); });
    for (; near != byDate.cend() && items.at(*near).localDay == locator.localDay
           && items.at(*near).captureEpochMs == locator.captureEpochMs; ++near) {
        if (isIt(*near))
            return *near;
    }
    if (!moved && !snap.ranked)
        return -1;
    // The photo's date changed (or it is gone): look everywhere.
    for (int i = 0; i < snap.loaded; ++i) {
        if (isIt(i))
            return i;
    }
    return -1;
}

bool PhotoRowModel::isLoadedThrough(const AssetLocator &locator) const {
    if (!m_snap)
        return false;
    if (m_snap->fullyLoaded())
        return true;
    if (m_snap->loaded == 0)
        return false;
    const GridAsset &last = m_snap->items.at(m_snap->loaded - 1);
    return last.localDay < locator.localDay
        || (last.localDay == locator.localDay && last.captureEpochMs < locator.captureEpochMs);
}

DayGroup PhotoRowModel::dayGroup(int localDay) const {
    if (!m_snap)
        return {};
    const auto &days = m_snap->days;
    const auto day = std::lower_bound(days.cbegin(), days.cend(), localDay,
                                      [](const DayGroup &d, int wanted) { return d.localDay > wanted; });
    return day != days.cend() && day->localDay == localDay ? *day : DayGroup{};
}

int PhotoRowModel::indexInDay(int localDay, int n) const {
    const DayGroup day = dayGroup(localDay);
    return n >= 0 && n < day.count ? day.first + n : -1;
}

int PhotoRowModel::indexNear(const AssetLocator &locator) const {
    if (!m_snap || m_snap->items.isEmpty())
        return -1;
    if (locator.nearbyAt >= 0 && m_snap->nearbyFrom >= 0) // these aren't by date: what has its place
        return std::min(m_snap->nearbyFrom + locator.nearbyAt, m_snap->size() - 1);
    const auto &days = m_snap->days;
    const auto day = std::lower_bound(days.cbegin(), days.cend(), locator.localDay,
                                      [](const DayGroup &d, int localDay) { return d.localDay > localDay; });
    if (day == days.cend())
        return m_snap->size() - 1;
    if (day->localDay != locator.localDay)
        return day->first;
    const int end = std::min(day->first + day->count, m_snap->loaded);
    for (int i = day->first; i < end; ++i) {
        if (m_snap->items.at(i).captureEpochMs <= locator.captureEpochMs)
            return i;
    }
    return std::max(day->first, end - 1);
}

int PhotoRowModel::indexOnOrAfterDay(int localDay, bool *earlier) const {
    if (earlier)
        *earlier = false;
    if (!m_snap || m_snap->days.isEmpty() || m_snap->days.first().localDay <= 0)
        return -1;
    // Days run newest first in every view (see CatalogSnapshot::days); undated ones (0) last.
    const auto &days = m_snap->days;
    const auto older = std::lower_bound(days.cbegin(), days.cend(), localDay,
                                        [](const DayGroup &d, int target) { return d.localDay >= target; });
    if (older == days.cbegin()) {
        if (earlier)
            *earlier = true;
        return days.first().first;
    }
    return std::prev(older)->first;
}

int PhotoRowModel::localDayAt(int flatIndex) const {
    const int d = m_snap ? m_snap->dayOfAsset(flatIndex) : -1;
    return d < 0 ? 0 : m_snap->days.at(d).localDay;
}

int PhotoRowModel::indexForKey(const QString &compositeKey) const {
    QByteArray src, id;
    if (!m_snap || !splitKey(compositeKey, &src, &id))
        return -1;
    for (int i = 0; i < m_snap->loaded; ++i) {
        if (m_snap->photo(i).hasKey(view(src), view(id)))
            return i;
    }
    return -1;
}

QVariantMap PhotoRowModel::assetAt(int flatIndex) const {
    if (!isLoaded(flatIndex))
        return {};
    return lightAssetToMap(*m_snap, flatIndex, true);
}

int PhotoRowModel::rowForAssetIndex(int flatIndex) const {
    if (!m_snap || flatIndex < 0 || flatIndex >= m_snap->size())
        return -1;
    if (dense())
        return denseRowOf(*m_snap, flatIndex, m_columns);
    const int d = m_snap->dayOfAsset(flatIndex);
    if (d < 0)
        return -1;
    return m_firstRow[d] + 1 + (flatIndex - m_snap->days[d].first) / m_columns;
}

int PhotoRowModel::dayCount() const {
    return m_snap ? int(m_snap->days.size()) - (m_snap->nearbyFrom < 0 ? 0 : 1) : 0;
}

int PhotoRowModel::dayForYearMonth(int year, int month) const {
    if (dayCount() == 0)
        return -1;
    const int ym = year * 100 + month;
    int bestInYearDay = -1;
    int bestInYearDist = 999;
    int bestOverallDay = 0;
    int bestOverallDist = 999999;
    const int targetOrdinal = year * 12 + month;

    for (int d = 0; d < dayCount(); ++d) {
        const int dy = m_snap->days[d].localDay / 10000;
        const int dm = (m_snap->days[d].localDay / 100) % 100;
        if (dy * 100 + dm == ym)
            return d;
        if (dy == year) {
            const int dist = std::abs(dm - month);
            if (dist < bestInYearDist) {
                bestInYearDist = dist;
                bestInYearDay = d;
            }
        }
        const int dist = std::abs((dy * 12 + dm) - targetOrdinal);
        if (dist < bestOverallDist) {
            bestOverallDist = dist;
            bestOverallDay = d;
        }
    }
    return bestInYearDay >= 0 ? bestInYearDay : bestOverallDay;
}

int PhotoRowModel::dayForYear(int year) const {
    if (dayCount() == 0)
        return -1;
    int bestDay = 0;
    int bestDist = 999999;
    for (int d = 0; d < dayCount(); ++d) {
        const int dy = m_snap->days[d].localDay / 10000;
        if (dy == year)
            return d;
        const int dist = std::abs(dy - year);
        if (dist < bestDist) {
            bestDist = dist;
            bestDay = d;
        }
    }
    return bestDay;
}

int PhotoRowModel::firstRowOfDay(int d) const {
    if (d < 0)
        return 0;
    return dense() ? denseRowOf(*m_snap, m_snap->days[d].first, m_columns) : m_firstRow[d];
}

int PhotoRowModel::firstRowForYearMonth(int year, int month) const {
    return firstRowOfDay(dayForYearMonth(year, month));
}

int PhotoRowModel::firstRowForYear(int year) const {
    return firstRowOfDay(dayForYear(year));
}

int PhotoRowModel::nearbyHeadingRow() const {
    if (!m_snap || m_snap->ranked || m_snap->nearbyFrom < 0)
        return -1;
    return dense() ? denseHeadingRow(*m_snap, m_columns) : m_firstRow[dayCount()];
}

int PhotoRowModel::firstIndexForYearMonth(int year, int month) const {
    const int d = dayForYearMonth(year, month);
    return d < 0 ? -1 : m_snap->days[d].first;
}

int PhotoRowModel::firstIndexForYear(int year) const {
    const int d = dayForYear(year);
    return d < 0 ? -1 : m_snap->days[d].first;
}

int PhotoRowModel::adjacentYearMonth(int flatIndex, int step) const {
    const int d = m_snap ? m_snap->dayOfAsset(flatIndex) : -1;
    if (d < 0 || step == 0)
        return -1;
    const auto yearMonth = [this](int day) { return day < dayCount() ? m_snap->days[day].localDay / 100 : -1; };
    const int from = yearMonth(d);
    for (int k = d + (step > 0 ? 1 : -1); k >= 0 && k < dayCount(); k += step > 0 ? 1 : -1) {
        if (yearMonth(k) != from)
            return yearMonth(k);
    }
    return -1;
}

int PhotoRowModel::assetIndexAt(int row, int col) const {
    if (row < 0 || row >= rowCount())
        return -1;
    const GridRow r = rowAt(row);
    if (r.isHeader || col < 0 || col >= r.count)
        return -1;
    return r.startIndex + col;
}

QString PhotoRowModel::monthLabelForRow(int rowIndex) const {
    if (rowIndex < 0 || rowIndex >= rowCount())
        return {};
    const int day = rowAt(rowIndex).localDay;
    if (day == kNearbyDay)
        return sectionLabel(*m_snap, m_snap->days.last());
    return formatMonthLabel(day / 10000, (day / 100) % 100);
}

QString PhotoRowModel::fullMonthLabel(int year, int month) const {
    if (year <= 0 || month < 1 || month > 12)
        return tr("Unknown Date");
    const int ym = year * 100 + month;
    const auto cached = m_fullMonthLabelCache.constFind(ym);
    if (cached != m_fullMonthLabelCache.constEnd())
        return cached.value();
    const QDate d(year, month, 1);
    const QString label = d.isValid() ? Translator::formatYearMonth(QLocale(), d, true) : tr("Unknown Date");
    m_fullMonthLabelCache.insert(ym, label);
    return label;
}

int PhotoRowModel::yearForRow(int rowIndex) const {
    if (rowIndex < 0 || rowIndex >= rowCount())
        return 0;
    return rowAt(rowIndex).localDay / 10000;
}

int PhotoRowModel::monthForRow(int rowIndex) const {
    if (rowIndex < 0 || rowIndex >= rowCount())
        return 0;
    return (rowAt(rowIndex).localDay / 100) % 100;
}

int PhotoRowModel::moveRowPreservingColumn(int currentFlatIndex, int deltaRows) const {
    const int total = totalAssets();
    const int rows = rowCount();
    if (total == 0 || rows == 0)
        return -1;
    const int idx = (currentFlatIndex < 0) ? 0 : qBound(0, currentFlatIndex, total - 1);
    if (deltaRows == 0)
        return idx;

    const int startRow = rowForAssetIndex(idx);
    if (startRow < 0 || startRow >= rows)
        return idx;

    const int col = idx - rowAt(startRow).startIndex;
    int targetRow = startRow;
    int remaining = qAbs(deltaRows);
    const int dir = (deltaRows > 0) ? 1 : -1;
    for (int probe = startRow + dir; probe >= 0 && probe < rows && remaining > 0; probe += dir) {
        const GridRow r = rowAt(probe);
        if (!r.isHeader && r.count > 0) {
            targetRow = probe;
            --remaining;
        }
    }

    const GridRow dest = rowAt(targetRow);
    if (dest.isHeader || dest.count <= 0)
        return idx;
    return dest.startIndex + qBound(0, col, dest.count - 1);
}

QVariantList PhotoRowModel::dateBuckets() const {
    QVariantList out;
    if (!m_snap)
        return out;
    const QVector<DayGroup> &days = m_snap->days;
    for (int d = 0; d < dayCount();) {
        const int first = d;
        const int ym = days[d].localDay / 100;
        int count = 0;
        for (; d < dayCount() && days[d].localDay / 100 == ym; ++d)
            count += days[d].count;
        const int year = ym / 100;
        out.push_back(QVariantMap{
            {QStringLiteral("year"), year},
            {QStringLiteral("month"), ym % 100},
            {QStringLiteral("label"), formatMonthLabel(year, ym % 100)},
            {QStringLiteral("yearLabel"), year > 0 ? QString::number(year) : QStringLiteral("?")},
            {QStringLiteral("count"), count},
            {QStringLiteral("firstRow"), firstRowOfDay(first)},
        });
    }
    return out;
}

// Only for new photos or a new language: nothing here depends on the column count, so a
// column change (every step of a zoom or a window resize) leaves it alone.
void PhotoRowModel::rebuildBuckets() {
    int monthCount = 0;
    QVariantList yearList;

    struct YearAccum {
        int year = 0;
        int total = 0;
        int monthCounts[12] = {0};
    };
    QVector<YearAccum> yearAccums;
    int maxYearCount = 1;
    int maxMonthCount = 1;

    if (m_snap) {
        for (int d = 0; d < dayCount(); ++d) {
            const DayGroup &day = m_snap->days[d];
            const int year = day.localDay / 10000;
            const int month = (day.localDay / 100) % 100;

            if (d == 0 || day.localDay / 100 != m_snap->days[d - 1].localDay / 100)
                ++monthCount;

            if (year > 0 && month >= 1 && month <= 12) {
                if (yearAccums.isEmpty() || yearAccums.last().year != year) {
                    YearAccum ya;
                    ya.year = year;
                    yearAccums.push_back(ya);
                }
                YearAccum &cur = yearAccums.last();
                cur.total += day.count;
                cur.monthCounts[month - 1] += day.count;
                if (cur.total > maxYearCount)
                    maxYearCount = cur.total;
                if (cur.monthCounts[month - 1] > maxMonthCount)
                    maxMonthCount = cur.monthCounts[month - 1];
            }
        }
    }

    const QLocale loc;
    QString shortNames[12];
    QString letters[12];
    for (int m = 1; m <= 12; ++m) {
        shortNames[m - 1] = loc.standaloneMonthName(m, QLocale::ShortFormat);
        const QString narrow = loc.standaloneMonthName(m, QLocale::NarrowFormat);
        letters[m - 1] = !narrow.isEmpty() ? narrow.left(1) : shortNames[m - 1].left(1);
    }

    yearList.reserve(yearAccums.size());
    for (const YearAccum &ya : yearAccums) {
        QVariantList months;
        months.reserve(12);
        int activeMonths = 0;
        for (int m = 1; m <= 12; ++m) {
            const int c = ya.monthCounts[m - 1];
            if (c > 0)
                ++activeMonths;
            months.push_back(QVariantMap{
                {QStringLiteral("year"), ya.year},
                {QStringLiteral("month"), m},
                {QStringLiteral("label"), formatMonthLabel(ya.year, m)},
                {QStringLiteral("fullLabel"), fullMonthLabel(ya.year, m)},
                {QStringLiteral("shortLabel"), shortNames[m - 1]},
                {QStringLiteral("letter"), letters[m - 1]},
                {QStringLiteral("count"), c},
                {QStringLiteral("hasPhotos"), c > 0},
            });
        }
        yearList.push_back(QVariantMap{
            {QStringLiteral("year"), ya.year},
            {QStringLiteral("yearLabel"), QString::number(ya.year)},
            {QStringLiteral("count"), ya.total},
            {QStringLiteral("activeMonths"), activeMonths},
            {QStringLiteral("maxYearCount"), maxYearCount},
            {QStringLiteral("maxMonthCount"), maxMonthCount},
            {QStringLiteral("months"), months},
        });
    }

    // Signalled with the next assetsChanged, once the model change in progress is done.
    m_bucketCountsDirty = m_bucketCountsDirty || monthCount != m_monthCount
                          || yearList.size() != m_yearBuckets.size();
    m_monthCount = monthCount;
    const bool nearby = m_snap && !m_snap->ranked && m_snap->nearbyFrom >= 0;
    const int nearbyCount = nearby ? m_snap->size() - m_snap->nearbyFrom : 0;
    const QString nearbyTitle = nearby ? sectionLabel(*m_snap, m_snap->days.last()) : QString();
    m_bucketCountsDirty = m_bucketCountsDirty || nearbyCount != m_nearbyCount || nearbyTitle != m_nearbyTitle;
    m_nearbyCount = nearbyCount;
    m_nearbyTitle = nearbyTitle;
    // An update that leaves the counts alone (a favorite, an edit) keeps the timeline
    // rail's delegates.
    if (yearList != m_yearBuckets) {
        m_yearBuckets = std::move(yearList);
        emit yearBucketsChanged();
    }
}

void PhotoRowModel::notifyAssetsChanged() {
    if (m_bucketCountsDirty) {
        m_bucketCountsDirty = false;
        emit bucketCountsChanged();
    }
    emit assetsChanged();
}

QVariantList PhotoRowModel::heroMaps(const QVector<int> &flatIndices, const std::vector<PhotoLook> *looks) const {
    QVariantList heroes;
    heroes.reserve(flatIndices.size());
    for (const int at : flatIndices) {
        const PhotoLook look = looks && size_t(at) < looks->size() ? (*looks)[size_t(at)] : PhotoLook();
        QVariantMap hero = lightAssetToMap(*m_snap, at, false);
        hero.insert(QStringLiteral("focusX"), focusPoint(look.focusX));
        hero.insert(QStringLiteral("focusY"), focusPoint(look.focusY));
        heroes.push_back(hero);
    }
    return heroes;
}

QVariantList PhotoRowModel::buildYearSummaries(const std::vector<PhotoLook> *looks, bool heroes) const {
    QVariantList out;
    if (!m_snap || m_snap->days.isEmpty())
        return out;

    out.reserve(m_yearBuckets.size());
    for (const QVariant &yv : m_yearBuckets) {
        const QVariantMap ym = yv.toMap();
        const int year = ym.value(QStringLiteral("year")).toInt();
        const QVariantList months = ym.value(QStringLiteral("months")).toList();

        QVariantList monthCounts;
        monthCounts.reserve(12);
        int yearMaxMonth = 1;
        for (const QVariant &mv : months) {
            const int c = mv.toMap().value(QStringLiteral("count")).toInt();
            monthCounts.push_back(c);
            if (c > yearMaxMonth)
                yearMaxMonth = c;
        }

        out.push_back(QVariantMap{
            {QStringLiteral("year"), year},
            {QStringLiteral("yearLabel"), ym.value(QStringLiteral("yearLabel"))},
            {QStringLiteral("count"), ym.value(QStringLiteral("count"))},
            {QStringLiteral("activeMonths"), ym.value(QStringLiteral("activeMonths"))},
            {QStringLiteral("monthCounts"), monthCounts},
            {QStringLiteral("maxMonthCount"), yearMaxMonth},
            {QStringLiteral("heroes"), heroes ? heroMaps(pickYearHeroes(*m_snap, year, 5, looks), looks) : QVariantList()},
        });
    }
    return out;
}

QVariantList PhotoRowModel::buildMonthSummaries(const std::vector<PhotoLook> *looks, bool heroes) const {
    QVariantList out;
    if (!m_snap || m_snap->days.isEmpty())
        return out;

    const QLocale loc;
    for (const QVariant &yv : m_yearBuckets) {
        const QVariantMap ym = yv.toMap();
        const int year = ym.value(QStringLiteral("year")).toInt();
        const QVariantList months = ym.value(QStringLiteral("months")).toList();
        // Newest month first within each year.
        for (int mIdx = int(months.size()) - 1; mIdx >= 0; --mIdx) {
            const QVariantMap mm = months.at(mIdx).toMap();
            const int count = mm.value(QStringLiteral("count")).toInt();
            if (count <= 0)
                continue;
            const int month = mm.value(QStringLiteral("month")).toInt();
            out.push_back(QVariantMap{
                {QStringLiteral("year"), year},
                {QStringLiteral("month"), month},
                {QStringLiteral("yearLabel"), ym.value(QStringLiteral("yearLabel"))},
                {QStringLiteral("label"), mm.value(QStringLiteral("label"))},
                {QStringLiteral("fullLabel"), mm.value(QStringLiteral("fullLabel"))},
                {QStringLiteral("monthName"), loc.standaloneMonthName(month, QLocale::LongFormat)},
                {QStringLiteral("count"), count},
                {QStringLiteral("heroes"), heroes ? heroMaps(pickMonthHeroes(*m_snap, year, month, 3, looks), looks) : QVariantList()},
            });
        }
    }
    return out;
}

QString PhotoRowModel::sectionLabel(const CatalogSnapshot &snap, const DayGroup &day) const {
    if (day.localDay != kNearbyDay)
        return formatDayLabel(day.localDay);
    return snap.nearbyTown.isEmpty() ? tr("Nearby") : tr("Near %1", "a town: photos taken around it").arg(snap.nearbyTown);
}

QString PhotoRowModel::formatDayLabel(int localDay) const {
    const QDate today = QDate::currentDate();
    if (m_dayLabelCacheDate != today) {
        m_dayLabelCache.clear();
        m_dayLabelCacheDate = today;
    }

    const auto cached = m_dayLabelCache.constFind(localDay);
    if (cached != m_dayLabelCache.constEnd())
        return cached.value();

    QString label;
    if (localDay <= 0) {
        label = tr("Unknown Date");
    } else {
        const int year = localDay / 10000;
        const int month = (localDay / 100) % 100;
        const int day = localDay % 100;
        const QDate date(year, month, day);
        if (!date.isValid())
            label = tr("Unknown Date");
        else if (date == today)
            label = tr("Today");
        else if (date == today.addDays(-1))
            label = tr("Yesterday");
        else
            // Use QLocale::LongFormat so every language formats dates naturally (not hardcoded US order).
            label = QLocale().toString(date, QLocale::LongFormat);
    }

    m_dayLabelCache.insert(localDay, label);
    return label;
}

QString PhotoRowModel::formatMonthLabel(int year, int month) const {
    if (year <= 0 || month < 1 || month > 12)
        return QStringLiteral("?");
    const int ym = year * 100 + month;
    const auto cached = m_monthLabelCache.constFind(ym);
    if (cached != m_monthLabelCache.constEnd())
        return cached.value();

    const QDate bucketDate(year, month, 1);
    const QString label = bucketDate.isValid()
        ? Translator::formatYearMonth(QLocale(), bucketDate, false)
        : QStringLiteral("?");
    m_monthLabelCache.insert(ym, label);
    return label;
}

// A tile's picture, for both forms of its data. The whole checksum: ThumbImageProvider finds the
// cached file by it, without the catalog row.
static QString thumbUrl(const QString &compositeKey, const QString &thumbChecksum) {
    return QStringLiteral("image://chitra/thumb/%1?r=%2")
        .arg(QString::fromUtf8(QUrl::toPercentEncoding(compositeKey)),
             thumbChecksum.isEmpty() ? QStringLiteral("0") : QString::fromUtf8(QUrl::toPercentEncoding(thumbChecksum)));
}

GridTile PhotoRowModel::gridTile(const CatalogSnapshot &snap, int flatIndex) const {
    const GridPhoto a = snap.photo(flatIndex);
    GridTile tile;
    tile.flatIndex = flatIndex;
    if (!a.isLoaded()) // startup fill: an empty tile in the right place, filled in shortly
        return tile;
    tile.compositeKey = a.compositeKey();
    tile.thumbUrl = thumbUrl(tile.compositeKey, a.string(GridText::ThumbChecksum));
    if (a.sourceId() == QLatin1String("upload"))
        tile.uploadId = a.assetId();
    tile.localDay = a.localDay;
    tile.isFavorite = favoriteValue(tile.compositeKey, a.isFavorite());
    tile.isVideo = a.isVideo();
    tile.isLivePhoto = a.isLivePhoto();
    if (tile.isVideo)
        tile.durationText = videoDurationText(a.durationSec);
    tile.isNew = m_newCutoffEpochMs > 0 && a.addedEpochMs > m_newCutoffEpochMs;
    return tile;
}

QVariantList PhotoRowModel::gridTiles(const CatalogSnapshot &snap, int first, int count) const {
    QVariantList tiles;
    tiles.reserve(count);
    for (int i = 0; i < count; ++i)
        tiles.push_back(QVariant::fromValue(gridTile(snap, first + i)));
    return tiles;
}

QVariantMap PhotoRowModel::lightAssetToMap(const CatalogSnapshot &snap, int flatIndex, bool includeDateText) const {
    const GridPhoto a = snap.photo(flatIndex);
    if (!a.isLoaded()) {
        // Not read yet (startup fill): an empty tile in the right place, filled in shortly.
        return QVariantMap{
            {QStringLiteral("flatIndex"), flatIndex},
            {QStringLiteral("compositeKey"), QString()},
            {QStringLiteral("thumbUrl"), QString()},
            {QStringLiteral("displayUrl"), QString()},
        };
    }
    const QString key = a.compositeKey();
    const QString encodedKey = QString::fromUtf8(QUrl::toPercentEncoding(key));
    const QString thumbChecksum = a.string(GridText::ThumbChecksum);
    const QString revPart = thumbChecksum.isEmpty() ? QStringLiteral("0") : QString::fromUtf8(QUrl::toPercentEncoding(thumbChecksum.left(16)));
    const QString thumbUrl = chitra::thumbUrl(key, thumbChecksum);
    const QString displayUrl = QStringLiteral("image://chitra/display/%1?r=%2").arg(encodedKey, revPart);

    const bool isNew = m_newCutoffEpochMs > 0 && a.addedEpochMs > m_newCutoffEpochMs;

    QVariantMap map{
        {QStringLiteral("flatIndex"), flatIndex},
        {QStringLiteral("sourceId"), a.sourceId()},
        {QStringLiteral("assetId"), a.assetId()},
        {QStringLiteral("compositeKey"), key},
        {QStringLiteral("filename"), a.string(GridText::Filename)},
        {QStringLiteral("localDay"), a.localDay},
        {QStringLiteral("width"), a.width},
        {QStringLiteral("height"), a.height},
        {QStringLiteral("isFavorite"), favoriteValue(key, a.isFavorite())},
        {QStringLiteral("isVideo"), a.isVideo()},
        {QStringLiteral("isLivePhoto"), a.isLivePhoto()},
        {QStringLiteral("durationText"), a.isVideo() ? videoDurationText(a.durationSec) : QString()},
        {QStringLiteral("isEdited"), a.isEdited()},
        {QStringLiteral("isShared"), a.isShared()},
        {QStringLiteral("isNew"), isNew},
        {QStringLiteral("thumbUrl"), thumbUrl},
        {QStringLiteral("displayUrl"), displayUrl},
    };
    if (includeDateText) {
        const QDateTime dt = captureTime(a.captureEpochMs, a.tzOffsetSec());
        map.insert(QStringLiteral("dateText"), QLocale().toString(dt, QLocale::ShortFormat));
    }
    return map;
}

} // namespace chitra
