#include "thumbwatchers.h"

#include <QPointer>
#include <QVector>

namespace chitra {

void ThumbWatchers::watch(QObject *tile, const QString &key) {
    if (!tile)
        return;
    auto known = m_keys.find(tile);
    if (known == m_keys.end()) {
        connect(tile, &QObject::destroyed, this, &ThumbWatchers::forget);
        known = m_keys.insert(tile, QString());
    }
    if (*known == key)
        return;
    if (!known->isEmpty())
        m_tiles.remove(*known, tile);
    *known = key;
    if (!key.isEmpty())
        m_tiles.insert(key, tile);
}

void ThumbWatchers::arrived(const QString &key) const {
    // A tile's handler can change what tiles show, so walk a copy.
    QVector<QPointer<QObject>> tiles;
    for (auto it = m_tiles.constFind(key); it != m_tiles.cend() && it.key() == key; ++it)
        tiles.push_back(it.value());
    for (const QPointer<QObject> &tile : std::as_const(tiles)) {
        if (tile)
            QMetaObject::invokeMethod(tile, "thumbArrived");
    }
}

void ThumbWatchers::forget(QObject *tile) {
    m_tiles.remove(m_keys.take(tile), tile);
}

} // namespace chitra
