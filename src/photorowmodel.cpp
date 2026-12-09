#include "photorowmodel.h"

#include <QDate>
#include <QDateTime>
#include <QLocale>
#include <QUrl>

namespace chitra {

namespace {

bool assetEquals(const LightAsset &a, const LightAsset &b) {
    return a.assetId == b.assetId
        && a.sourceId == b.sourceId
        && a.localDay == b.localDay
        && a.flags == b.flags
        && a.thumbChecksum == b.thumbChecksum
        && a.editedChecksum == b.editedChecksum
        && a.originalChecksum == b.originalChecksum
        && a.filename == b.filename
        && a.localPath == b.localPath
        && a.captureEpochMs == b.captureEpochMs
        && a.addedEpochMs == b.addedEpochMs
        && a.width == b.width
        && a.height == b.height;
}

bool assetsEqual(const QVector<LightAsset> &a, const QVector<LightAsset> &b) {
    if (a.size() != b.size())
        return false;
    for (int i = 0; i < a.size(); ++i) {
        if (!assetEquals(a[i], b[i]))
            return false;
    }
    return true;
}

bool isPrefixPreservingAppend(const QVector<LightAsset> &oldItems, const QVector<LightAsset> &newItems) {
    if (oldItems.isEmpty() || newItems.size() < oldItems.size())
        return false;
    for (int i = 0; i < oldItems.size(); ++i) {
        if (!assetEquals(oldItems[i], newItems[i]))
            return false;
    }
    return true;
}

bool rowsIdentical(const PhotoRowModel::GridRow &a, const QVector<LightAsset> &oldItems,
                   const PhotoRowModel::GridRow &b, const QVector<LightAsset> &newItems) {
    if (a.isHeader != b.isHeader || a.localDay != b.localDay
        || a.startIndex != b.startIndex || a.count != b.count) {
        return false;
    }
    if (a.isHeader)
        return a.headerLabel == b.headerLabel;
    for (int k = 0; k < a.count; ++k) {
        if (!assetEquals(oldItems[a.startIndex + k], newItems[b.startIndex + k]))
            return false;
    }
    return true;
}

} // namespace

PhotoRowModel::PhotoRowModel(QObject *parent) : QAbstractListModel(parent) {}

int PhotoRowModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_rows.size();
}

QVariant PhotoRowModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size())
        return {};

    const GridRow &row = m_rows.at(index.row());
    switch (role) {
    case IsHeaderRole:      return row.isHeader;
    case LocalDayRole:      return row.localDay;
    case HeaderLabelRole:   return row.headerLabel;
    case HeaderCountRole:   return row.count;
    case RowStartIndexRole: return row.startIndex;
    case RowTileCountRole:  return row.count;
    case RowTilesRole: {
        if (row.isHeader)
            return QVariantList{};
        QVariantList tiles;
        tiles.reserve(row.count);
        for (int i = 0; i < row.count; ++i)
            tiles.push_back(lightAssetToMap(row.startIndex + i, false));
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
    m_columns = clamped;
    QVector<LightAsset> current = std::move(m_items);
    applyReset(std::move(current));
    emit columnsChanged();
    emit assetsChanged();
}

void PhotoRowModel::setNewCutoffEpochMs(qint64 epochMs) {
    if (m_newCutoffEpochMs == epochMs)
        return;
    m_newCutoffEpochMs = epochMs;
    if (!m_rows.isEmpty())
        emit dataChanged(index(0), index(m_rows.size() - 1), {RowTilesRole});
    emit assetsChanged();
}

bool PhotoRowModel::setAssets(QVector<LightAsset> assets) {
    // Fast no-op path: skip all layout & signal churn when nothing actually changed.
    if (assetsEqual(m_items, assets))
        return false;

    // Transitioning to or from empty has no existing delegates to preserve.
    if (m_rows.isEmpty() || assets.isEmpty()) {
        applyReset(std::move(assets));
        emit assetsChanged();
        return true;
    }

    const bool prefixAppend = isPrefixPreservingAppend(m_items, assets);
    BuiltLayout next = buildLayout(assets);
    const int oldRowCount = m_rows.size();
    const int newRowCount = next.rows.size();

    int commonPrefix = 0;
    const int maxCommon = qMin(oldRowCount, newRowCount);
    while (commonPrefix < maxCommon) {
        const bool same = prefixAppend
            ? (m_rows[commonPrefix].isHeader == next.rows[commonPrefix].isHeader
               && m_rows[commonPrefix].localDay == next.rows[commonPrefix].localDay
               && m_rows[commonPrefix].startIndex == next.rows[commonPrefix].startIndex
               && m_rows[commonPrefix].count == next.rows[commonPrefix].count)
            : rowsIdentical(m_rows[commonPrefix], m_items, next.rows[commonPrefix], assets);
        if (!same)
            break;
        ++commonPrefix;
    }

    auto commitItems = [&](QVector<LightAsset> &&incoming) {
        if (prefixAppend) {
            const int oldItemCount = m_items.size();
            m_items = std::move(incoming);
            m_keyToAssetIndex.reserve(m_items.size());
            for (int i = oldItemCount; i < m_items.size(); ++i)
                m_keyToAssetIndex.insert(m_items[i].compositeKey(), i);
        } else {
            m_items = std::move(incoming);
            m_keyToAssetIndex.clear();
            m_keyToAssetIndex.reserve(m_items.size());
            for (int i = 0; i < m_items.size(); ++i)
                m_keyToAssetIndex.insert(m_items[i].compositeKey(), i);
        }
        m_assetToRow = std::move(next.assetToRow);
        m_dateBuckets = std::move(next.dateBuckets);
    };

    // Zero-reset incremental updates for pure tail appends, timezone inversions,
    // multi-zone (PrimarySync + SharedSync-*) inserts, metadata edits, and deletions.
    if (newRowCount > oldRowCount) {
        commitItems(std::move(assets));
        for (int r = commonPrefix; r < oldRowCount; ++r)
            m_rows[r] = std::move(next.rows[r]);
        if (commonPrefix < oldRowCount)
            emit dataChanged(index(commonPrefix), index(oldRowCount - 1));

        beginInsertRows(QModelIndex(), oldRowCount, newRowCount - 1);
        m_rows.reserve(newRowCount);
        for (int r = oldRowCount; r < newRowCount; ++r)
            m_rows.push_back(std::move(next.rows[r]));
        endInsertRows();
    } else if (newRowCount == oldRowCount) {
        int lastChanged = newRowCount - 1;
        while (lastChanged > commonPrefix
               && rowsIdentical(m_rows[lastChanged], m_items, next.rows[lastChanged], assets)) {
            --lastChanged;
        }
        commitItems(std::move(assets));
        for (int r = commonPrefix; r <= lastChanged; ++r)
            m_rows[r] = std::move(next.rows[r]);
        if (commonPrefix <= lastChanged)
            emit dataChanged(index(commonPrefix), index(lastChanged));
    } else {
        beginRemoveRows(QModelIndex(), newRowCount, oldRowCount - 1);
        commitItems(std::move(assets));
        m_rows = std::move(next.rows);
        endRemoveRows();

        if (commonPrefix < newRowCount)
            emit dataChanged(index(commonPrefix), index(newRowCount - 1));
    }

    emit assetsChanged();
    return true;
}

void PhotoRowModel::reformatLabels() {
    m_dayLabelCache.clear();
    m_monthLabelCache.clear();
    m_dayLabelCacheDate = QDate();
    if (m_rows.isEmpty())
        return;
    QVector<LightAsset> current = std::move(m_items);
    applyReset(std::move(current));
    emit assetsChanged();
}

int PhotoRowModel::indexForKey(const QString &compositeKey) const {
    return m_keyToAssetIndex.value(compositeKey, -1);
}

QVariantMap PhotoRowModel::assetAt(int flatIndex) const {
    if (flatIndex < 0 || flatIndex >= m_items.size())
        return {};
    return lightAssetToMap(flatIndex, true);
}

int PhotoRowModel::rowForAssetIndex(int flatIndex) const {
    if (flatIndex < 0 || flatIndex >= m_assetToRow.size())
        return -1;
    return m_assetToRow.at(flatIndex);
}

int PhotoRowModel::firstRowForYearMonth(int year, int month) const {
    for (const QVariant &v : m_dateBuckets) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("year")).toInt() == year
            && m.value(QStringLiteral("month")).toInt() == month) {
            return m.value(QStringLiteral("firstRow")).toInt();
        }
    }
    return 0;
}

int PhotoRowModel::assetIndexAt(int row, int col) const {
    if (row < 0 || row >= m_rows.size())
        return -1;
    const GridRow &r = m_rows.at(row);
    if (r.isHeader || col < 0 || col >= r.count)
        return -1;
    return r.startIndex + col;
}

QString PhotoRowModel::monthLabelForRow(int rowIndex) const {
    if (rowIndex < 0 || rowIndex >= m_rows.size())
        return {};
    const int day = m_rows.at(rowIndex).localDay;
    const int year = day / 10000;
    const int month = (day / 100) % 100;
    return formatMonthLabel(year, month);
}

int PhotoRowModel::moveRowPreservingColumn(int currentFlatIndex, int deltaRows) const {
    if (m_items.isEmpty() || m_rows.isEmpty())
        return -1;
    const int idx = (currentFlatIndex < 0) ? 0 : qBound(0, currentFlatIndex, m_items.size() - 1);
    if (deltaRows == 0)
        return idx;

    const int startRow = rowForAssetIndex(idx);
    if (startRow < 0 || startRow >= m_rows.size())
        return idx;

    const int col = idx - m_rows.at(startRow).startIndex;
    int targetRow = startRow;
    int remaining = qAbs(deltaRows);
    const int dir = (deltaRows > 0) ? 1 : -1;
    for (int probe = startRow + dir; probe >= 0 && probe < m_rows.size() && remaining > 0; probe += dir) {
        if (!m_rows.at(probe).isHeader && m_rows.at(probe).count > 0) {
            targetRow = probe;
            --remaining;
        }
    }

    const GridRow &dest = m_rows.at(targetRow);
    if (dest.isHeader || dest.count <= 0)
        return idx;
    return dest.startIndex + qBound(0, col, dest.count - 1);
}

void PhotoRowModel::applyReset(QVector<LightAsset> items) {
    beginResetModel();
    m_items = std::move(items);
    m_keyToAssetIndex.clear();
    m_keyToAssetIndex.reserve(m_items.size());
    for (int i = 0; i < m_items.size(); ++i)
        m_keyToAssetIndex.insert(m_items[i].compositeKey(), i);

    BuiltLayout built = buildLayout(m_items);
    m_rows = std::move(built.rows);
    m_assetToRow = std::move(built.assetToRow);
    m_dateBuckets = std::move(built.dateBuckets);
    endResetModel();
}

PhotoRowModel::BuiltLayout PhotoRowModel::buildLayout(const QVector<LightAsset> &items) const {
    BuiltLayout out;
    const int n = items.size();
    out.assetToRow.resize(n);
    out.rows.reserve(n / qMax(1, m_columns) + 256);

    int currentYm = -1;
    QVariantMap currentBucket;
    int i = 0;

    while (i < n) {
        const int day = items[i].localDay;
        int dayEnd = i + 1;
        while (dayEnd < n && items[dayEnd].localDay == day)
            ++dayEnd;

        const int dayCount = dayEnd - i;
        const int headerRowIndex = out.rows.size();

        GridRow header;
        header.isHeader = true;
        header.localDay = day;
        header.headerLabel = formatDayLabel(day);
        header.startIndex = i;
        header.count = dayCount;
        out.rows.push_back(std::move(header));

        const int year = day / 10000;
        const int month = (day / 100) % 100;
        const int ym = year * 100 + month;
        if (ym != currentYm) {
            if (currentYm != -1)
                out.dateBuckets.push_back(currentBucket);
            currentYm = ym;
            const QString monthLabel = formatMonthLabel(year, month);
            currentBucket = QVariantMap{
                {QStringLiteral("year"), year},
                {QStringLiteral("month"), month},
                {QStringLiteral("label"), monthLabel},
                {QStringLiteral("yearLabel"), year > 0 ? QString::number(year) : QStringLiteral("?")},
                {QStringLiteral("count"), dayCount},
                {QStringLiteral("firstRow"), headerRowIndex},
            };
        } else {
            currentBucket[QStringLiteral("count")] = currentBucket[QStringLiteral("count")].toInt() + dayCount;
        }

        for (int pos = i; pos < dayEnd; pos += m_columns) {
            const int slice = qMin(m_columns, dayEnd - pos);
            const int rowIdx = out.rows.size();
            GridRow tileRow;
            tileRow.isHeader = false;
            tileRow.localDay = day;
            tileRow.startIndex = pos;
            tileRow.count = slice;
            out.rows.push_back(std::move(tileRow));

            for (int k = 0; k < slice; ++k)
                out.assetToRow[pos + k] = rowIdx;
        }

        i = dayEnd;
    }

    if (currentYm != -1)
        out.dateBuckets.push_back(currentBucket);

    return out;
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

QVariantMap PhotoRowModel::lightAssetToMap(int flatIndex, bool includeDateText) const {
    const LightAsset &a = m_items.at(flatIndex);
    const QString key = a.compositeKey();
    const QString encodedKey = QString::fromUtf8(QUrl::toPercentEncoding(key));
    const QString revPart = a.thumbChecksum.isEmpty() ? QStringLiteral("0") : QString::fromUtf8(QUrl::toPercentEncoding(a.thumbChecksum.left(16)));
    const QString thumbUrl = QStringLiteral("image://chitra/thumb/%1?r=%2").arg(encodedKey, revPart);
    const QString displayUrl = QStringLiteral("image://chitra/display/%1?r=%2").arg(encodedKey, revPart);

    const bool isNew = m_newCutoffEpochMs > 0 && a.addedEpochMs > m_newCutoffEpochMs;

    QVariantMap map{
        {QStringLiteral("flatIndex"), flatIndex},
        {QStringLiteral("sourceId"), a.sourceId},
        {QStringLiteral("assetId"), a.assetId},
        {QStringLiteral("compositeKey"), key},
        {QStringLiteral("filename"), a.filename},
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
        {QStringLiteral("localPath"), a.localPath},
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
