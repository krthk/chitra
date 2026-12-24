// Tells the grid tile that waits for a thumbnail, and no other, that it arrived.
//
// A signal every tile listens to runs one handler per tile for every thumbnail, which adds
// up while a sync fills a dense grid. Here a tile registers the photo it shows and an arrival
// is a hash lookup. A tile the view reuses registers again with its new photo, so it never
// hears about the old one.

#pragma once

#include <QHash>
#include <QMultiHash>
#include <QObject>
#include <QString>

namespace chitra {

class ThumbWatchers : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;

    // tile has a thumbArrived() method. An empty key: it shows no photo.
    void watch(QObject *tile, const QString &key);
    void arrived(const QString &key) const;

private:
    void forget(QObject *tile);

    QHash<QObject *, QString> m_keys;
    QMultiHash<QString, QObject *> m_tiles;
};

} // namespace chitra
