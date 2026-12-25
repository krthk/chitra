// Tells the grid tile that waits for a thumbnail, and no other, that it arrived.
//
// A signal every tile listens to runs one handler per tile for every thumbnail, which adds
// up while a sync fills a dense grid. Here a tile registers the photo it shows and an arrival
// is a hash lookup. A tile the view reuses registers again with its new photo, so it never
// hears about the old one.

#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QMultiHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QVector>

namespace chitra {

class ThumbWatchers : public QObject {
    Q_OBJECT
public:
    explicit ThumbWatchers(QObject *parent = nullptr);

    // tile has a thumbArrived() method. An empty key: it shows no photo.
    void watch(QObject *tile, const QString &key);
    void arrived(const QString &key) const;

    // Shared 180 ms grace timer for LoadingThumbnail items so each tile needs no QQmlTimer (#375).
    // item has an onGraceExpired() method.
    void armGrace(QObject *item, int delayMs = 180);
    void cancelGrace(QObject *item);

private:
    struct GraceEntry {
        QPointer<QObject> item;
        qint64 deadlineMs = 0;
    };

    void forget(QObject *tile);
    void fireExpiredGrace();

    QHash<QObject *, QString> m_keys;
    QMultiHash<QString, QObject *> m_tiles;
    QHash<QObject *, GraceEntry> m_grace;
    QElapsedTimer m_clock;
    QTimer m_graceTimer;
};

} // namespace chitra
