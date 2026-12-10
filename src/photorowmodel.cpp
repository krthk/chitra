#include "photorowmodel.h"

#include <QDate>
#include <QDateTime>
#include <QLocale>
#include <QUrl>

#include <algorithm>

namespace chitra {

namespace {

const QVector<int> kNoRows{0};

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

PhotoRowModel::PhotoRowModel(QObject *parent) : QAbstractListModel(parent), m_firstRow(kNoRows) {}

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
    case HeaderLabelRole:   return header ? formatDayLabel(day.localDay) : QString();
    case HeaderCountRole:   return count;
    case RowStartIndexRole: return start;
    case RowTileCountRole:  return count;
    case RowTilesRole: {
        if (header)
            return QVariantList{};
        QVariantList tiles;
        tiles.reserve(count);
        for (int i = 0; i < count; ++i)
            tiles.push_back(lightAssetToMap(*loc.snap, start + i, false));
        return tiles;
    }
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

void PhotoRowModel::setColumns(int cols) {
    const int clamped = qBound(1, cols, 24);
    if (m_columns == clamped)
        return;
    emit columnsAboutToChange();
    if (!m_snap || m_snap->days.isEmpty()) {
        m_columns = clamped;
        if (m_snap)
            m_firstRow = computeFirstRows(*m_snap, m_columns);
        emit columnsChanged();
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
    rebuildBucketsIfChanged();
    emit columnsChanged();
    emit assetsChanged();
}

void PhotoRowModel::setNewCutoffEpochMs(qint64 epochMs) {
    if (m_newCutoffEpochMs == epochMs)
        return;
    m_newCutoffEpochMs = epochMs;
    const int rows = rowCount();
    if (rows > 0)
        emit dataChanged(index(0), index(rows - 1), {RowTilesRole});
    emit assetsChanged();
}

void PhotoRowModel::resetSnapshot(SnapshotPtr snap) {
    beginResetModel();
    m_transition = Transition();
    m_snap = std::move(snap);
    m_firstRow = m_snap ? computeFirstRows(*m_snap, m_columns) : kNoRows;
    endResetModel();
    rebuildBuckets();
    emit assetsChanged();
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

    const int oldTotal = m_snap->size();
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
    const bool bucketsChanged = rebuildBucketsIfChanged();
    if (bucketsChanged || oldTotal != m_snap->size() || firstChanged >= 0)
        emit assetsChanged();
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

void PhotoRowModel::fillLoaded(int from, QVector<GridAsset> &&chunk) {
    if (!m_snap || chunk.isEmpty() || from < 0 || from + chunk.size() > m_snap->items.size())
        return;
    const int end = from + int(chunk.size());
    for (int k = 0; k < chunk.size(); ++k)
        m_snap->items[from + k] = std::move(chunk[k]);
    m_snap->loaded = qMax(m_snap->loaded, end);
    const int firstRow = qMax(0, rowForAssetIndex(from) - 1);
    const int lastRow = rowForAssetIndex(end - 1);
    if (lastRow >= firstRow)
        emit dataChanged(index(firstRow), index(lastRow), {RowTilesRole});
}

bool PhotoRowModel::setAssets(const QVector<LightAsset> &assets) {
    auto next = std::make_shared<CatalogSnapshot>();
    next->items.reserve(assets.size());
    for (const LightAsset &a : assets)
        next->items.push_back(GridAsset::fromLightAsset(a));
    next->loaded = next->size();
    next->rebuildDays();
    if (m_snap) {
        next->maxRowid = m_snap->maxRowid;
        if (m_snap->items == next->items)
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
    m_dayLabelCacheDate = QDate();
    const int rows = rowCount();
    if (rows == 0)
        return;
    emit dataChanged(index(0), index(rows - 1));
    rebuildBuckets();
    emit assetsChanged();
}

LightAsset PhotoRowModel::assetDetail(int flatIndex) const {
    if (!m_snap || flatIndex < 0 || flatIndex >= m_snap->items.size())
        return {};
    return m_snap->items.at(flatIndex).toLightAsset();
}

QString PhotoRowModel::compositeKeyAt(int flatIndex) const {
    if (!isLoaded(flatIndex))
        return {};
    return m_snap->items.at(flatIndex).compositeKey();
}

AssetLocator PhotoRowModel::locatorAt(int flatIndex) const {
    if (!isLoaded(flatIndex))
        return {};
    const GridAsset &a = m_snap->items.at(flatIndex);
    return AssetLocator{a.compositeKey(), a.localDay, a.captureEpochMs};
}

int PhotoRowModel::findAsset(const AssetLocator &locator) const {
    QByteArray src, id;
    if (!m_snap || !locator.isValid() || !splitKey(locator.key, &src, &id))
        return -1;
    const auto &items = m_snap->items;
    const auto begin = items.cbegin();
    const auto end = items.cbegin() + m_snap->loaded;
    // Grid order is (localDay DESC, captureEpochMs DESC, ...): find the first photo at the
    // locator's position, then check the few that share it.
    auto it = std::lower_bound(begin, end, locator, [](const GridAsset &a, const AssetLocator &l) {
        if (a.localDay != l.localDay)
            return a.localDay > l.localDay;
        return a.captureEpochMs > l.captureEpochMs;
    });
    for (; it != end && it->localDay == locator.localDay && it->captureEpochMs == locator.captureEpochMs; ++it) {
        if (it->hasKey(view(src), view(id)))
            return int(it - begin);
    }
    // The photo's date changed (or it is gone): look everywhere.
    for (auto scan = begin; scan != end; ++scan) {
        if (scan->hasKey(view(src), view(id)))
            return int(scan - begin);
    }
    return -1;
}

int PhotoRowModel::indexForKey(const QString &compositeKey) const {
    QByteArray src, id;
    if (!m_snap || !splitKey(compositeKey, &src, &id))
        return -1;
    for (int i = 0; i < m_snap->loaded; ++i) {
        if (m_snap->items[i].hasKey(view(src), view(id)))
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
    if (!m_snap)
        return -1;
    const int d = m_snap->dayOfAsset(flatIndex);
    if (d < 0)
        return -1;
    return m_firstRow[d] + 1 + (flatIndex - m_snap->days[d].first) / m_columns;
}

int PhotoRowModel::firstRowForYearMonth(int year, int month) const {
    if (!m_snap)
        return 0;
    const int ym = year * 100 + month;
    for (int d = 0; d < m_snap->days.size(); ++d) {
        if (m_snap->days[d].localDay / 100 == ym)
            return m_firstRow[d];
    }
    return 0;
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
    return formatMonthLabel(day / 10000, (day / 100) % 100);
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

void PhotoRowModel::rebuildBuckets() {
    QVariantList buckets;
    if (m_snap) {
        int currentYm = -1;
        QVariantMap bucket;
        for (int d = 0; d < m_snap->days.size(); ++d) {
            const DayGroup &day = m_snap->days[d];
            const int year = day.localDay / 10000;
            const int month = (day.localDay / 100) % 100;
            const int ym = year * 100 + month;
            if (ym != currentYm) {
                if (currentYm != -1)
                    buckets.push_back(bucket);
                currentYm = ym;
                bucket = QVariantMap{
                    {QStringLiteral("year"), year},
                    {QStringLiteral("month"), month},
                    {QStringLiteral("label"), formatMonthLabel(year, month)},
                    {QStringLiteral("yearLabel"), year > 0 ? QString::number(year) : QStringLiteral("?")},
                    {QStringLiteral("count"), day.count},
                    {QStringLiteral("firstRow"), m_firstRow[d]},
                };
            } else {
                bucket[QStringLiteral("count")] = bucket[QStringLiteral("count")].toInt() + day.count;
            }
        }
        if (currentYm != -1)
            buckets.push_back(bucket);
    }
    m_dateBuckets = std::move(buckets);
}

bool PhotoRowModel::rebuildBucketsIfChanged() {
    const QVariantList before = m_dateBuckets;
    rebuildBuckets();
    return before != m_dateBuckets;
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
        ? QLocale().toString(bucketDate, QStringLiteral("MMM yyyy"))
        : QStringLiteral("?");
    m_monthLabelCache.insert(ym, label);
    return label;
}

QVariantMap PhotoRowModel::lightAssetToMap(const CatalogSnapshot &snap, int flatIndex, bool includeDateText) const {
    const GridAsset &a = snap.items.at(flatIndex);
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
    const QString thumbChecksum = a.string(GridAsset::ThumbChecksum);
    const QString revPart = thumbChecksum.isEmpty() ? QStringLiteral("0") : QString::fromUtf8(QUrl::toPercentEncoding(thumbChecksum.left(16)));
    const QString thumbUrl = QStringLiteral("image://chitra/thumb/%1?r=%2").arg(encodedKey, revPart);
    const QString displayUrl = QStringLiteral("image://chitra/display/%1?r=%2").arg(encodedKey, revPart);

    const bool isNew = m_newCutoffEpochMs > 0 && a.addedEpochMs > m_newCutoffEpochMs;

    QVariantMap map{
        {QStringLiteral("flatIndex"), flatIndex},
        {QStringLiteral("sourceId"), a.sourceId()},
        {QStringLiteral("assetId"), a.assetId()},
        {QStringLiteral("compositeKey"), key},
        {QStringLiteral("filename"), a.string(GridAsset::Filename)},
        {QStringLiteral("localDay"), a.localDay},
        {QStringLiteral("width"), a.width},
        {QStringLiteral("height"), a.height},
        {QStringLiteral("isFavorite"), a.isFavorite()},
        {QStringLiteral("isVideo"), a.isVideo()},
        {QStringLiteral("isLivePhoto"), a.isLivePhoto()},
        {QStringLiteral("isEdited"), a.isEdited()},
        {QStringLiteral("isShared"), a.isShared()},
        {QStringLiteral("isLocal"), a.isLocal()},
        {QStringLiteral("isNew"), isNew},
        {QStringLiteral("localPath"), a.string(GridAsset::LocalPath)},
        {QStringLiteral("thumbUrl"), thumbUrl},
        {QStringLiteral("displayUrl"), displayUrl},
    };
    if (includeDateText) {
        const QDateTime dt = QDateTime::fromMSecsSinceEpoch(a.captureEpochMs);
        map.insert(QStringLiteral("dateText"), QLocale().toString(dt, QLocale::ShortFormat));
    }
    return map;
}

} // namespace chitra
