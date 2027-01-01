#include "burstcontroller.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QPointer>
#include <QThreadPool>

#include <algorithm>
#include <cmath>
#include <tuple>
#include <utility>

#include "cachemanager.h"
#include "catalogdb.h"
#include "thumbimageprovider.h"

namespace chitra {

namespace {

// What the viewer and its strip show of a photo.
bool sameDetails(const LightAsset &a, const LightAsset &b) {
    const auto of = [](const LightAsset &p) {
        return std::tie(p.filename, p.thumbChecksum, p.editedChecksum, p.originalChecksum, p.captureEpochMs, p.addedEpochMs,
                        p.tzOffsetSec, p.localDay, p.width, p.height, p.flags, p.durationSec);
    };
    return of(a) == of(b);
}

} // namespace

QVariant BurstFrames::data(const QModelIndex &index, int role) const {
    if (index.row() < 0 || index.row() >= m_frames.size())
        return {};
    const LightAsset &frame = m_frames.at(index.row());
    switch (role) {
    case KeyRole:      return frame.compositeKey();
    case ThumbUrlRole: return imageUrl(frame, QStringLiteral("thumb"));
    case TopRole:      return frame.compositeKey() == m_top;
    }
    return {};
}

QHash<int, QByteArray> BurstFrames::roleNames() const {
    return {{KeyRole, "key"}, {ThumbUrlRole, "thumbUrl"}, {TopRole, "isTop"}};
}

void BurstFrames::reset(const QString &top, QVector<LightAsset> frames) {
    if (m_frames.isEmpty() && frames.isEmpty())
        return;
    beginResetModel();
    m_top = top;
    m_frames = std::move(frames);
    endResetModel();
}

int BurstFrames::indexOf(const QString &key) const {
    for (int i = 0; i < m_frames.size(); ++i) {
        if (m_frames.at(i).compositeKey() == key)
            return i;
    }
    return -1;
}

BurstController::BurstController(QThreadPool *pool, const CatalogDb *db, CacheManager *cache, Hooks hooks, QObject *parent)
    : QObject(parent), m_pool(pool), m_db(db), m_cache(cache), m_hooks(std::move(hooks)) {
    m_rest.setSingleShot(true);
    m_rest.setInterval(150);
    connect(&m_rest, &QTimer::timeout, this, &BurstController::requestPeekFrame);
}

void BurstController::read(const QStringList &tops, Also also, const Gen &gen,
                           std::function<void(const QVector<QVector<Frame>> &)> done) {
    m_pool->start([self = QPointer<BurstController>(this), db = m_db, cache = m_cache, tops, also, whole = m_hooks.whole(), gen,
                   asked = gen->load(), done = std::move(done)] {
        if (*gen != asked) // the pointer is past that tile
            return;
        QElapsedTimer timer;
        timer.start();
        QVector<QVector<Frame>> stacks;
        for (const QString &top : tops) {
            const auto [sourceId, assetId] = splitCompositeKey(top);
            QVector<Frame> frames;
            for (const LightAsset &asset : db->loadBurstFrames(sourceId, assetId, whole)) {
                if (*gen != asked)
                    return;
                Frame frame{asset};
                if (also == Also::Pictures) {
                    for (const QString &key : CacheManager::lookupKeys(asset, CacheTier::Thumb))
                        frame.here = frame.here || !cache->lookupPath(key, CacheTier::Thumb, false).isEmpty();
                }
                frames.push_back(std::move(frame));
            }
            if (also == Also::Folded) { // read last: one that became a favorite since the others were read isn't among them
                QSet<QString> folded;
                for (const LightAsset &asset : db->loadBurstFrames(sourceId, assetId, false))
                    folded.insert(asset.assetId);
                for (Frame &frame : frames)
                    frame.folded = frame.asset.assetId != assetId && folded.contains(frame.asset.assetId);
            }
            stacks.push_back(std::move(frames));
        }
        QMetaObject::invokeMethod(qApp, [self, stacks, gen, asked, done, ms = timer.elapsed()] {
            if (!self)
                return;
            if (ms >= 100)
                self->m_hooks.log(QStringLiteral("Reading the frames of %1 bursts took %2 ms.").arg(stacks.size()).arg(ms));
            if (*gen == asked)
                done(stacks);
        }, Qt::QueuedConnection);
    });
}

// The grid's tile.

bool BurstController::startPeek(const QString &key) {
    if (key == m_peek.key)
        return false;
    dropPeek();
    m_peek.key = key;
    readPeek();
    return true;
}

void BurstController::readPeek() {
    ++*m_peekGen;
    read({m_peek.key}, Also::Pictures, m_peekGen, [this](const QVector<QVector<Frame>> &stacks) {
        m_peek.frames = stacks.first();
        if (m_peek.frames.size() < 2) { // it changed since the grid was read
            endPeek();
            return;
        }
        int top = 0;
        while (top < m_peek.frames.size() - 1 && m_peek.frames.at(top).asset.compositeKey() != m_peek.key)
            ++top;
        showPeek((m_peek.at >= 0 ? int(std::floor(m_peek.at * peekCount())) : top) + m_peek.steps);
    });
}

void BurstController::peek(const QString &key, double at) {
    const bool started = startPeek(key);
    m_peek.at = at;
    m_peek.steps = 0; // those were from where the pointer was
    if (started)
        emit peekChanged();
    else if (m_peek.index >= 0)
        showPeek(int(std::floor(at * peekCount())));
}

void BurstController::stepPeek(const QString &key, int delta) {
    const bool started = startPeek(key);
    if (m_peek.index >= 0) {
        showPeek(m_peek.index + delta);
        return;
    }
    m_peek.steps += delta;
    if (started)
        emit peekChanged();
}

void BurstController::showPeek(int index) {
    index = qBound(0, index, peekCount() - 1);
    if (index == m_peek.index)
        return;
    m_peek.index = index;
    showPeekPicture();
    emit peekChanged();
}

void BurstController::showPeekPicture() {
    const Frame &frame = m_peek.frames.at(m_peek.index);
    m_rest.stop();
    if (frame.asset.compositeKey() == m_peek.key)
        m_peek.url.clear();
    else if (frame.here)
        m_peek.url = imageUrl(frame.asset, QStringLiteral("thumb"));
    else
        m_rest.start();
}

// The frame on show has been looked at for a while, or there is room for it now.
void BurstController::requestPeekFrame() {
    if (m_peek.index < 0)
        return;
    const Frame &frame = m_peek.frames.at(m_peek.index);
    const QString key = frame.asset.compositeKey();
    if (frame.here || frame.failed || key == m_peek.key || m_peek.asked.contains(key) || m_peek.asked.size() >= kMaxRequests)
        return;
    m_peek.asked.insert(key);
    m_hooks.request(LightAsset(frame.asset)); // a copy: it can fail at once, which comes back here
}

void BurstController::frameLoaded(const QString &key, bool ok) {
    if (m_peek.key.isEmpty())
        return;
    m_peek.asked.remove(key);
    for (int i = 0; i < m_peek.frames.size(); ++i) {
        Frame &frame = m_peek.frames[i];
        if (frame.asset.compositeKey() != key)
            continue;
        frame.here = ok;
        frame.failed = !ok;
        if (ok && i == m_peek.index) {
            showPeekPicture();
            emit peekChanged();
        }
    }
    if (!m_rest.isActive())
        requestPeekFrame();
}

void BurstController::endPeek() {
    if (m_peek.key.isEmpty())
        return;
    dropPeek();
    emit peekChanged();
}

void BurstController::dropPeek() {
    ++*m_peekGen;
    m_rest.stop();
    const Peek ended = std::exchange(m_peek, {});
    for (const Frame &frame : ended.frames) {
        if (ended.asked.contains(frame.asset.compositeKey()))
            m_hooks.cancel(frame.asset);
    }
}

// The viewer's strip.

void BurstController::openStack(const QString &key, int count) {
    const bool had = m_stack.count > 0;
    clearStack();
    m_stack.key = key;
    if (count > 1) {
        m_stack.count = count;
        if (m_peek.key == key && m_peek.index >= 0) {
            QVector<LightAsset> frames;
            for (const Frame &frame : std::as_const(m_peek.frames))
                frames.push_back(frame.asset);
            setFrames(std::move(frames), m_peek.index);
            checkStack(); // the peek's own check may have been under way
        } else {
            readStack();
        }
    }
    endPeek();
    if (had || count > 1)
        emit stackChanged();
}

void BurstController::readStack() {
    ++*m_stackGen;
    read({m_stack.key}, Also::Nothing, m_stackGen, [this](const QVector<QVector<Frame>> &stacks) {
        QVector<LightAsset> frames;
        for (const Frame &frame : stacks.first())
            frames.push_back(frame.asset);
        setFrames(std::move(frames), -1);
        emit stackChanged();
        if (const int steps = std::exchange(m_stack.steps, 0))
            step(steps);
    });
}

void BurstController::closeStack() {
    const bool had = m_stack.count > 0;
    clearStack();
    if (had)
        emit stackChanged();
}

void BurstController::clearStack() {
    ++*m_stackGen;
    m_stack.key.clear();
    m_stack.count = 0;
    m_stack.current = -1;
    m_stack.steps = 0;
    m_stack.lastStep = 0;
    m_stack.frames.reset({}, {});
}

// current: -1 for the top photo.
void BurstController::setFrames(QVector<LightAsset> frames, int current) {
    if (frames.size() < 2) { // it changed since the grid was read
        m_stack.count = 0;
        m_stack.current = -1;
        m_stack.frames.reset({}, {});
        return;
    }
    m_stack.count = int(frames.size());
    m_stack.frames.reset(m_stack.key, std::move(frames));
    m_stack.current = current >= 0 ? current : qMax(0, m_stack.frames.indexOf(m_stack.key));
}

void BurstController::show(int index) {
    if (m_stack.current < 0 || index < 0 || index >= m_stack.count || index == m_stack.current)
        return;
    m_stack.current = index;
    m_stack.lastStep = 0;
    emit frameChanged(true, true);
    emit stackChanged();
}

void BurstController::step(int delta) {
    if (m_stack.current < 0) {
        if (m_stack.count > 0)
            m_stack.steps += delta;
        return;
    }
    const int index = qBound(0, m_stack.current + delta, m_stack.count - 1);
    if (index == m_stack.current)
        return;
    m_stack.current = index;
    m_stack.lastStep = delta < 0 ? -1 : 1;
    emit frameChanged(true, true);
    emit stackChanged();
}

std::optional<LightAsset> BurstController::frameAt(int index) const {
    if (m_stack.current < 0 || index < 0 || index >= m_stack.count)
        return std::nullopt;
    return m_stack.frames.m_frames.at(index);
}

std::optional<LightAsset> BurstController::frameOnShow() const {
    auto frame = frameAt(m_stack.current);
    return frame && frame->compositeKey() != m_stack.key ? frame : std::nullopt;
}

// Keeps those of the strip's frames that are in `left`, as they are there. None is added: a frame that got a tile of its
// own stays, one that joined the burst comes with the next visit.
void BurstController::keepFrames(const QVector<LightAsset> &left) {
    QVector<LightAsset> &frames = m_stack.frames.m_frames;
    const LightAsset before = frames.at(m_stack.current);
    QHash<QString, LightAsset> now;
    for (const LightAsset &frame : left)
        now.insert(frame.compositeKey(), frame);
    // Without its top photo it is no stack: the viewer's photo went too, and the next one is on its way.
    if (!now.contains(m_stack.key))
        return;
    bool changed = false;
    for (int i = int(frames.size()) - 1; i >= 0; --i) {
        const auto frame = now.constFind(frames.at(i).compositeKey());
        if (frame == now.cend()) {
            m_stack.frames.beginRemoveRows({}, i, i);
            frames.removeAt(i);
            m_stack.frames.endRemoveRows();
            if (i < m_stack.current)
                --m_stack.current;
            changed = true;
        } else if (!sameDetails(*frame, frames.at(i))) {
            frames[i] = *frame;
            emit m_stack.frames.dataChanged(m_stack.frames.index(i), m_stack.frames.index(i));
            changed = true;
        }
    }
    if (!changed)
        return;
    m_stack.count = int(frames.size());
    m_stack.current = qMin(m_stack.current, m_stack.count - 1); // the next frame, or the last one
    const LightAsset after = frames.at(m_stack.current);
    if (m_stack.count < 2)
        setFrames({}, -1);
    if (after.compositeKey() != before.compositeKey())
        emit frameChanged(true, false);
    else if (!sameDetails(after, before))
        emit frameChanged(false, false);
    emit stackChanged();
}

void BurstController::framesDeleted(const QSet<QString> &keys) {
    if (m_stack.current < 0)
        return;
    QVector<LightAsset> left = m_stack.frames.m_frames;
    if (left.removeIf([&](const LightAsset &a) { return keys.contains(a.compositeKey()); }) > 0)
        keepFrames(left);
}

void BurstController::setFavorite(const QSet<QString> &keys, bool favorite) {
    if (m_stack.current < 0)
        return;
    QVector<LightAsset> frames = m_stack.frames.m_frames;
    for (LightAsset &frame : frames) {
        if (keys.contains(frame.compositeKey()))
            frame.flags = favorite ? frame.flags | FlagFavorite : frame.flags & ~FlagFavorite;
    }
    keepFrames(frames);
}

// The delete question.

void BurstController::list(const QStringList &ids, const QSet<QString> &tops, Listed done) {
    m_listing = true;
    emit listingChanged();
    QStringList keys;
    for (const QString &id : ids) {
        if (const QString key = QStringLiteral("icloud|") + id; tops.contains(key))
            keys << key;
    }
    ++*m_listGen;
    read(keys, Also::Folded, m_listGen, [this, ids, keys, done = std::move(done)](const QVector<QVector<Frame>> &stacks) {
        m_listing = false;
        emit listingChanged();
        QStringList all, folded;
        for (const QString &id : ids) {
            all << id;
            const qsizetype i = keys.indexOf(QStringLiteral("icloud|") + id);
            for (const Frame &frame : i < 0 ? QVector<Frame>() : stacks.at(i)) {
                if (frame.asset.assetId != id)
                    all << frame.asset.assetId;
                if (frame.folded)
                    folded << frame.asset.assetId;
            }
        }
        done(all, folded);
    });
}

// One frame can take another's place, which no count tells: what is open is compared frame by frame, and a read under
// way starts again.
void BurstController::catalogChanged(const QHash<QString, int> &counts) {
    if (m_peek.index >= 0 && counts.value(m_peek.key) != peekCount()) {
        endPeek();
    } else if (m_peek.index >= 0) {
        read({m_peek.key}, Also::Nothing, m_peekGen, [this](const QVector<QVector<Frame>> &stacks) {
            const QVector<Frame> &now = stacks.first();
            if (!std::equal(now.cbegin(), now.cend(), m_peek.frames.cbegin(), m_peek.frames.cend(), [](const Frame &a, const Frame &b) {
                    return a.asset.compositeKey() == b.asset.compositeKey();
                }))
                endPeek();
        });
    } else if (!m_peek.key.isEmpty()) {
        readPeek();
    }
    if (m_stack.current >= 0)
        checkStack();
    else if (m_stack.count > 0)
        readStack();
}

void BurstController::checkStack() {
    m_pool->start([self = QPointer<BurstController>(this), db = m_db, frames = m_stack.frames.m_frames, gen = m_stackGen->load()] {
        QMetaObject::invokeMethod(qApp, [self, left = db->stillThere(frames), gen] {
            if (!self || gen != *self->m_stackGen || self->m_stack.current < 0)
                return;
            const QString &top = self->m_stack.key;
            if (std::none_of(left.cbegin(), left.cend(), [&](const LightAsset &a) { return a.compositeKey() == top; }))
                emit self->topGone();
            else
                self->keepFrames(left);
        }, Qt::QueuedConnection);
    });
}

void BurstController::reset() {
    endPeek();
    closeStack();
    ++*m_listGen;
    if (std::exchange(m_listing, false))
        emit listingChanged();
}

} // namespace chitra
