#include "photorowmodel.h"

#include <QDate>
#include <QDateTime>
#include <QLocale>
#include <QUrl>

namespace chitra {

namespace {

bool isPrefixPreservingAppend(const QVector<LightAsset> &oldItems, const QVector<LightAsset> &newItems) {
    if (oldItems.isEmpty() || newItems.size() < oldItems.size())
        return false;
    for (int i = 0; i < oldItems.size(); ++i) {
        const LightAsset &a = oldItems[i];
        const LightAsset &b = newItems[i];
        if (a.assetId != b.assetId || a.sourceId != b.sourceId
            || a.localDay != b.localDay || a.flags != b.flags) {
            return false;
        }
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
            tiles.push_back(lightAssetToMap(row.startIndex + i));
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
    applyReset(std::move(m_items));
    emit columnsChanged();
}

void PhotoRowModel::setNewCutoffEpochMs(qint64 epochMs) {
    if (m_newCutoffEpochMs == epochMs)
        return;
    m_newCutoffEpochMs = epochMs;
    if (!m_rows.isEmpty())
        emit dataChanged(index(0), index(m_rows.size() - 1), {RowTilesRole});
    emit assetsChanged();
}

void PhotoRowModel::setAssets(QVector<LightAsset> assets) {
    // Fast path for newest-first crawl appends: insert only the newly appended tail rows
    // so visible tiles in the viewport are never destroyed, recreated, or flickered!
    if (isPrefixPreservingAppend(m_items, assets)) {
        if (assets.size() == m_items.size())
            return;

        BuiltLayout next = buildLayout(assets);
        const int oldRowCount = m_rows.size();
        const int newRowCount = next.rows.size();

        int commonPrefix = 0;
        const int maxCommon = qMin(oldRowCount, newRowCount);
        while (commonPrefix < maxCommon) {
            const GridRow &o = m_rows[commonPrefix];
            const GridRow &n = next.rows[commonPrefix];
            if (o.isHeader != n.isHeader || o.localDay != n.localDay
                || o.startIndex != n.startIndex || o.count != n.count) {
                break;
            }
            ++commonPrefix;
        }

        if (newRowCount >= oldRowCount) {
            const int oldItemCount = m_items.size();
            m_items = std::move(assets);
            m_keyToAssetIndex.reserve(m_items.size());
            for (int i = oldItemCount; i < m_items.size(); ++i)
                m_keyToAssetIndex.insert(m_items[i].compositeKey(), i);
            m_assetToRow = std::move(next.assetToRow);
            m_dateBuckets = std::move(next.dateBuckets);

            // Update any modified trailing rows (e.g. a day header whose count grew or its partial last row).
            for (int r = commonPrefix; r < oldRowCount; ++r)
                m_rows[r] = next.rows[r];
            if (commonPrefix < oldRowCount)
                emit dataChanged(index(commonPrefix), index(oldRowCount - 1));

            // Append strictly new rows at the bottom.
            if (newRowCount > oldRowCount) {
                beginInsertRows(QModelIndex(), oldRowCount, newRowCount - 1);
                m_rows.reserve(newRowCount);
                for (int r = oldRowCount; r < newRowCount; ++r)
                    m_rows.push_back(std::move(next.rows[r]));
                endInsertRows();
            }

            emit assetsChanged();
            return;
        }
    }

    applyReset(std::move(assets));
    emit assetsChanged();
}

void PhotoRowModel::reformatLabels() {
    if (m_rows.isEmpty())
        return;
    applyReset(std::move(m_items));
    emit assetsChanged();
}

int PhotoRowModel::indexForKey(const QString &compositeKey) const {
    return m_keyToAssetIndex.value(compositeKey, -1);
}

QVariantMap PhotoRowModel::assetAt(int flatIndex) const {
    if (flatIndex < 0 || flatIndex >= m_items.size())
        return {};
    return lightAssetToMap(flatIndex);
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
            const QDate bucketDate(year, qBound(1, month, 12), 1);
            const QString monthLabel = bucketDate.isValid()
                ? QLocale().toString(bucketDate, QStringLiteral("MMM yyyy"))
                : QStringLiteral("?");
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
    if (localDay <= 0)
        return tr("Unknown Date");
    const int year = localDay / 10000;
    const int month = (localDay / 100) % 100;
    const int day = localDay % 100;
    const QDate date(year, month, day);
    if (!date.isValid())
        return tr("Unknown Date");

    const QDate today = QDate::currentDate();
    if (date == today)
        return tr("Today");
    if (date == today.addDays(-1))
        return tr("Yesterday");

    // Use QLocale::LongFormat so every language formats dates naturally (not hardcoded US order).
    return QLocale().toString(date, QLocale::LongFormat);
}

QVariantMap PhotoRowModel::lightAssetToMap(int flatIndex) const {
    const LightAsset &a = m_items.at(flatIndex);
    const QString key = a.compositeKey();
    const QString encodedKey = QString::fromUtf8(QUrl::toPercentEncoding(key));
    const QString revPart = a.thumbChecksum.isEmpty() ? QStringLiteral("0") : QString::fromUtf8(QUrl::toPercentEncoding(a.thumbChecksum.left(16)));
    const QString thumbUrl = QStringLiteral("image://chitra/thumb/%1?r=%2").arg(encodedKey, revPart);
    const QString displayUrl = QStringLiteral("image://chitra/display/%1?r=%2").arg(encodedKey, revPart);

    const QDateTime dt = QDateTime::fromMSecsSinceEpoch(a.captureEpochMs);
    const bool isNew = m_newCutoffEpochMs > 0 && a.addedEpochMs > m_newCutoffEpochMs;

    return QVariantMap{
        {QStringLiteral("flatIndex"), flatIndex},
        {QStringLiteral("sourceId"), a.sourceId},
        {QStringLiteral("assetId"), a.assetId},
        {QStringLiteral("compositeKey"), key},
        {QStringLiteral("filename"), a.filename},
        {QStringLiteral("localDay"), a.localDay},
        {QStringLiteral("dateText"), QLocale().toString(dt, QLocale::ShortFormat)},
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
}

} // namespace chitra
