#include "thumbwatchers.h"

namespace chitra {

ThumbWatchers::ThumbWatchers(QObject *parent) : QObject(parent) {
    m_clock.start();
    m_graceTimer.setSingleShot(true);
    connect(&m_graceTimer, &QTimer::timeout, this, &ThumbWatchers::fireExpiredGrace);
}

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

void ThumbWatchers::armGrace(QObject *item, int delayMs) {
    if (!item)
        return;
    const int waitMs = qMax(1, delayMs);
    const qint64 deadline = m_clock.elapsed() + waitMs;
    m_grace.insert(item, GraceEntry{item, deadline});
    if (!m_graceTimer.isActive() || m_graceTimer.remainingTime() > waitMs)
        m_graceTimer.start(waitMs);
}

void ThumbWatchers::cancelGrace(QObject *item) {
    if (!item || m_grace.isEmpty())
        return;
    m_grace.remove(item);
    if (m_grace.isEmpty() && m_graceTimer.isActive())
        m_graceTimer.stop();
}

void ThumbWatchers::fireExpiredGrace() {
    if (m_grace.isEmpty())
        return;
    const qint64 now = m_clock.elapsed();
    QVector<QPointer<QObject>> due;
    for (auto it = m_grace.begin(); it != m_grace.end();) {
        if (it->item.isNull()) {
            it = m_grace.erase(it);
        } else if (it->deadlineMs <= now) {
            due.push_back(it->item);
            it = m_grace.erase(it);
        } else {
            ++it;
        }
    }
    for (const QPointer<QObject> &item : std::as_const(due)) {
        if (item)
            QMetaObject::invokeMethod(item.data(), "onGraceExpired");
    }
    if (!m_grace.isEmpty() && !m_graceTimer.isActive()) {
        qint64 next = -1;
        for (auto it = m_grace.cbegin(); it != m_grace.cend(); ++it) {
            if (!it->item.isNull() && (next < 0 || it->deadlineMs < next))
                next = it->deadlineMs;
        }
        if (next >= 0)
            m_graceTimer.start(int(qMax<qint64>(1, next - m_clock.elapsed())));
    }
}

} // namespace chitra
