// One sidebar album section (My Albums or Shared Albums) as rows that keep their delegates.
//
// Backend works out the whole ordered list again on every sort or catalog change; setRows()
// turns the difference into moves, inserts, removes and per-row updates, so an album that only
// changed place keeps its row and its decoded cover.

#pragma once

#include <QAbstractListModel>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>

namespace chitra {

struct AlbumRow {
    QString sourceId;
    QString albumId;
    QString kind; // "album", "folder" or "shared"
    QString title;
    QString parentId;
    int depth = 0;
    int itemCount = 0;
    qint64 lastUpdatedEpochMs = 0;
    QString coverKey;
    QString coverUrl;
    bool expanded = false;
    bool hasChildren = false;
    bool canPost = false; // a Shared Album that takes the user's posts

    bool operator==(const AlbumRow &o) const;
    bool operator!=(const AlbumRow &o) const { return !(*this == o); }
    QVariantMap toMap() const;
};

class AlbumsModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    // Grows with every change of the rows, for bindings on what contains() answers.
    Q_PROPERTY(int revision READ revision NOTIFY revisionChanged)

public:
    enum Roles { ModelDataRole = Qt::UserRole + 1 }; // the row as a map, built when a view reads it

    using QAbstractListModel::QAbstractListModel;

    int rowCount(const QModelIndex &parent = QModelIndex()) const override { return parent.isValid() ? 0 : count(); }
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const { return int(m_rows.size()); }
    int revision() const { return m_revision; }
    QVariantList rows() const;
    // Rows are told apart by sourceId and albumId, which must be unique in the list.
    void setRows(const QVector<AlbumRow> &rows);
    Q_INVOKABLE bool contains(const QString &albumId) const;
    // A Shared Album of the list that takes the user's posts.
    Q_INVOKABLE bool canPost(const QString &albumId) const;

signals:
    void countChanged();
    void revisionChanged();

private:
    void updateRows(const QVector<AlbumRow> &rows);

    QVector<AlbumRow> m_rows;
    int m_revision = 0;
};

} // namespace chitra
