#include "albumsmodel.h"

#include <QHash>

#include <algorithm>
#include <limits>
#include <utility>

namespace chitra {

namespace {

// Past this, a list view takes longer to follow the moves than to build its rows again:
// reversing 600 albums cost 170 ms in moves and 95 ms in new rows.
constexpr int kMaxMoves = 256;

// How many rows move when each is put in place from the top down: those with a row above them
// that belongs below. `order` holds each row's wanted place.
int movesDown(const QVector<int> &order) {
    int moves = 0;
    int highest = -1;
    for (int place : order) {
        moves += place < highest;
        highest = std::max(highest, place);
    }
    return moves;
}

// The same from the bottom up: those with a row below them that belongs above.
int movesUp(const QVector<int> &order) {
    int moves = 0;
    int lowest = std::numeric_limits<int>::max();
    for (auto it = order.crbegin(); it != order.crend(); ++it) {
        moves += *it > lowest;
        lowest = std::min(lowest, *it);
    }
    return moves;
}

} // namespace

bool AlbumRow::operator==(const AlbumRow &o) const {
    return albumId == o.albumId && sourceId == o.sourceId && kind == o.kind && title == o.title
        && parentId == o.parentId && depth == o.depth && itemCount == o.itemCount
        && lastUpdatedEpochMs == o.lastUpdatedEpochMs && coverKey == o.coverKey && coverUrl == o.coverUrl
        && expanded == o.expanded && hasChildren == o.hasChildren && canPost == o.canPost;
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
    if (kind == QLatin1String("shared")) {
        map.insert(QStringLiteral("canPost"), canPost);
    } else { // Shared Albums don't nest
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

bool AlbumsModel::canPost(const QString &albumId) const {
    return std::any_of(m_rows.cbegin(), m_rows.cend(),
                       [&](const AlbumRow &row) { return row.albumId == albumId && row.canPost; });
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

    // An album that rises is one move from the top down, one that sinks is one from the bottom up.
    const int down = movesDown(order);
    const int up = movesUp(order);
    if (std::min(down, up) > kMaxMoves) {
        beginResetModel();
        m_rows = rows;
        endResetModel();
        return;
    }

    // The rows that stay, into their order among themselves.
    QVector<int> sorted = order;
    std::sort(sorted.begin(), sorted.end());
    const auto move = [&](int from, int to) {
        beginMoveRows(QModelIndex(), from, from, QModelIndex(), to > from ? to + 1 : to);
        m_rows.move(from, to);
        order.move(from, to);
        endMoveRows();
    };
    if (down <= up) {
        for (int at = 0; at < order.size(); ++at)
            if (order.at(at) != sorted.at(at))
                move(int(order.indexOf(sorted.at(at), at)), at);
    } else {
        for (int at = int(order.size()) - 1; at >= 0; --at)
            if (order.at(at) != sorted.at(at))
                move(int(order.lastIndexOf(sorted.at(at), at)), at);
    }

    // New rows between them, and what changed in the rest. sorted.at(next) is the place of the
    // next row that was there before.
    for (int i = 0, next = 0; i < rows.size(); ++i) {
        const int end = next < sorted.size() ? sorted.at(next) : int(rows.size());
        if (i < end) {
            beginInsertRows(QModelIndex(), i, end - 1);
            for (int k = i; k < end; ++k)
                m_rows.insert(k, rows.at(k));
            endInsertRows();
            i = end - 1;
            continue;
        }
        ++next;
        if (m_rows.at(i) != rows.at(i)) {
            m_rows[i] = rows.at(i);
            emit dataChanged(index(i), index(i), {ModelDataRole});
        }
    }
}

} // namespace chitra
