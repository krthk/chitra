#include "albumsmodel.h"

#include <QHash>

#include <algorithm>
#include <utility>

namespace chitra {

namespace {

// Past this, a list view takes longer to follow the moves than to build its rows again:
// reversing 600 albums cost 170 ms in moves and 95 ms in new rows.
constexpr int kMaxMoves = 256;

// How many moves setRows() makes to put `order` (each row's wanted place) in ascending order.
int movesNeeded(QVector<int> order) {
    int moves = 0;
    for (int at = 0; at < order.size(); ++at) {
        const int from = int(std::min_element(order.cbegin() + at, order.cend()) - order.cbegin());
        if (from != at) {
            order.move(from, at);
            ++moves;
        }
    }
    return moves;
}

} // namespace

bool AlbumRow::operator==(const AlbumRow &o) const {
    return albumId == o.albumId && sourceId == o.sourceId && kind == o.kind && title == o.title
        && parentId == o.parentId && depth == o.depth && itemCount == o.itemCount
        && lastUpdatedEpochMs == o.lastUpdatedEpochMs && coverKey == o.coverKey && coverUrl == o.coverUrl && expanded == o.expanded && hasChildren == o.hasChildren;
}

QVariantMap AlbumRow::toMap() const {
    QVariantMap map{
        {QStringLiteral("sourceId"), sourceId},
        {QStringLiteral("albumId"), albumId},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("title"), title},
        {QStringLiteral("itemCount"), itemCount},
        {QStringLiteral("lastUpdatedEpochMs"), lastUpdatedEpochMs},
        {QStringLiteral("coverKey"), coverKey},
        {QStringLiteral("coverUrl"), coverUrl},
    };
    if (kind != QLatin1String("shared")) { // Shared Albums don't nest
        map.insert(QStringLiteral("parentId"), parentId);
        map.insert(QStringLiteral("depth"), depth);
        map.insert(QStringLiteral("expanded"), expanded);
        map.insert(QStringLiteral("hasChildren"), hasChildren);
    }
    return map;
}

QVariant AlbumsModel::data(const QModelIndex &index, int role) const {
    if (role != ModelDataRole || !checkIndex(index, CheckIndexOption::IndexIsValid | CheckIndexOption::ParentIsInvalid))
        return {};
    return m_rows.at(index.row()).toMap();
}

QHash<int, QByteArray> AlbumsModel::roleNames() const {
    return {{ModelDataRole, "modelData"}};
}

QVariantList AlbumsModel::rows() const {
    QVariantList out;
    out.reserve(m_rows.size());
    for (const AlbumRow &row : m_rows)
        out.push_back(row.toMap());
    return out;
}

bool AlbumsModel::contains(const QString &albumId) const {
    return std::any_of(m_rows.cbegin(), m_rows.cend(), [&](const AlbumRow &row) { return row.albumId == albumId; });
}

void AlbumsModel::setRows(const QVector<AlbumRow> &rows) {
    if (rows == m_rows)
        return;
    const int countBefore = count();
    updateRows(rows);
    ++m_revision;
    emit revisionChanged();
    if (count() != countBefore)
        emit countChanged();
}

void AlbumsModel::updateRows(const QVector<AlbumRow> &rows) {
    // Each current row's place in the new list, -1 for a row that goes.
    QHash<std::pair<QString, QString>, int> places;
    places.reserve(rows.size());
    for (int i = 0; i < rows.size(); ++i)
        places.insert({rows.at(i).sourceId, rows.at(i).albumId}, i);
    QVector<int> order;
    order.reserve(m_rows.size());
    for (const AlbumRow &row : std::as_const(m_rows))
        order.push_back(places.value({row.sourceId, row.albumId}, -1));

    for (int last = count() - 1; last >= 0; --last) {
        if (order.at(last) >= 0)
            continue;
        int first = last;
        while (first > 0 && order.at(first - 1) < 0)
            --first;
        beginRemoveRows(QModelIndex(), first, last);
        m_rows.remove(first, last - first + 1);
        order.remove(first, last - first + 1);
        endRemoveRows();
        last = first;
    }

    if (movesNeeded(order) > kMaxMoves) {
        beginResetModel();
        m_rows = rows;
        endResetModel();
        return;
    }

    // From the top down, bring each row to its place: rows above i are final.
    for (int i = 0; i < rows.size(); ++i) {
        const int from = int(order.indexOf(i, i));
        if (from < 0) { // a run of new rows
            int end = i + 1;
            while (end < rows.size() && !order.contains(end))
                ++end;
            beginInsertRows(QModelIndex(), i, end - 1);
            for (int k = i; k < end; ++k) {
                m_rows.insert(k, rows.at(k));
                order.insert(k, k);
            }
            endInsertRows();
            i = end - 1;
            continue;
        }
        if (from != i) {
            beginMoveRows(QModelIndex(), from, from, QModelIndex(), i);
            m_rows.move(from, i);
            order.move(from, i);
            endMoveRows();
        }
        if (m_rows.at(i) != rows.at(i)) {
            m_rows[i] = rows.at(i);
            emit dataChanged(index(i), index(i), {ModelDataRole});
        }
    }
}

} // namespace chitra
