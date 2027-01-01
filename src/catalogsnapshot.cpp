#include "catalogsnapshot.h"

#include <QCoreApplication>
#include <QThread>
#include <QThreadPool>

#include <algorithm>
#include <atomic>
#include <climits>
#include <iterator>
#include <numeric>
#include <utility>
#include <vector>

namespace chitra {

namespace {

std::atomic<void (*)()> g_snapshotFreed{nullptr};

QString toQString(std::string_view v) {
    return v.empty() ? QString() : QString::fromUtf8(v.data(), qsizetype(v.size()));
}

quint64 editedChecksumHash(std::string_view sourceId, std::string_view assetId, std::string_view editedChecksum) {
    quint64 h = 14695981039346656037ULL;
    const auto mix = [&](std::string_view s) {
        for (unsigned char c : s) {
            h ^= c;
            h *= 1099511628211ULL;
        }
        h ^= 0xffULL;
        h *= 1099511628211ULL;
    };
    mix(sourceId);
    mix(assetId);
    mix(editedChecksum);
    return h;
}

void freeSnapshot(CatalogSnapshot *snap) {
    const auto free = [snap] {
        if (const auto hook = g_snapshotFreed.load())
            hook();
        delete snap;
    };
    const QCoreApplication *app = QCoreApplication::instance();
    if (app && app->thread() == QThread::currentThread())
        QThreadPool::globalInstance()->start(free);
    else
        free();
}

} // namespace

void GridAsset::setSize(int w, int h) {
    constexpr int kMax = 0xFFFF;
    w = qMax(0, w);
    h = qMax(0, h);
    if (const int longEdge = qMax(w, h); longEdge > kMax) {
        const auto scaled = [longEdge](int v) { return v > 0 ? qMax(1, int(qint64(v) * kMax / longEdge)) : 0; };
        w = scaled(w);
        h = scaled(h);
    }
    width = quint16(w);
    height = quint16(h);
}

GridAsset GridText::add(const GridAssetRow &row) {
    GridAsset a = row.asset;
    a.arena = 0;
    const auto isSource = [&](const QByteArray &s) {
        return std::string_view(s.constData(), size_t(s.size())) == row.sourceId;
    };
    const auto known = std::find_if(m_sources.cbegin(), m_sources.cend(), isSource);
    const qsizetype source = known - m_sources.cbegin();
    if (known == m_sources.cend()) {
        if (source >= GridAsset::kMaxSources)
            return a; // stays an empty tile; Chitra has three sources
        m_sources.push_back(QByteArray(row.sourceId.data(), qsizetype(row.sourceId.size())));
    }
    a.source = quint64(source);

    if (m_arenas.isEmpty() || m_startArena || m_arenas.constLast().size() >= kArenaBytes) {
        if (m_arenas.size() >= GridAsset::kMaxArenas)
            return a; // over 8,000 full arenas
        squeeze();
        m_arenas.push_back(QByteArray());
        m_startArena = false;
    }
    const std::string_view fields[FieldCount] = {row.assetId, row.filename, row.thumbChecksum};
    qsizetype total = 0;
    for (const auto &f : fields)
        total += qsizetype(f.size()) + 1;
    QByteArray &arena = m_arenas.last();
    const qsizetype offset = arena.size();
    arena.resize(offset + total);
    char *w = arena.data() + offset;
    for (const auto &f : fields) {
        w = std::copy(f.begin(), f.end(), w);
        *w++ = '\0';
    }
    a.arena = quint64(m_arenas.size());
    a.textOffset = quint32(offset);
    return a;
}

void GridText::startArena() {
    squeeze();
    m_startArena = true;
}

void GridText::squeeze() {
    // A shared arena was squeezed before it was shared, and would be copied here.
    if (!m_arenas.isEmpty() && m_arenas.last().isDetached())
        m_arenas.last().squeeze();
}

std::string_view GridText::from(const GridAsset &a) const {
    const QByteArray &arena = m_arenas.at(int(a.arena) - 1);
    return std::string_view(arena.constData(), size_t(arena.size())).substr(a.textOffset);
}

std::string_view GridText::field(const GridAsset &a, Field f) const {
    if (!a.isLoaded())
        return {};
    std::string_view rest = from(a);
    for (int i = 0; i < int(f); ++i)
        rest.remove_prefix(rest.find('\0') + 1);
    return rest.substr(0, rest.find('\0'));
}

std::string_view GridText::source(const GridAsset &a) const {
    if (!a.isLoaded())
        return {};
    const QByteArray &s = m_sources.at(int(a.source));
    return std::string_view(s.constData(), size_t(s.size()));
}

bool GridText::same(const GridAsset &a, const GridText &other, const GridAsset &b) const {
    if (!a.isLoaded() || !b.isLoaded())
        return a.isLoaded() == b.isLoaded();
    if (source(a) != other.source(b))
        return false;
    const std::string_view mine = from(a), others = other.from(b);
    if (mine.data() == others.data())
        return true;
    size_t length = 0;
    for (int i = 0; i < FieldCount; ++i)
        length = mine.find('\0', length) + 1;
    return mine.substr(0, length) == others.substr(0, length);
}

QString GridPhoto::string(GridText::Field f) const {
    return toQString(field(f));
}

QString GridPhoto::sourceId() const {
    return toQString(source());
}

QString GridPhoto::compositeKey() const {
    return sourceId() + QLatin1Char('|') + assetId();
}

GridAssetRow GridPhoto::row() const {
    return {*this, source(), field(GridText::AssetId), field(GridText::Filename), field(GridText::ThumbChecksum)};
}

LightAsset GridPhoto::toLightAsset() const {
    LightAsset a;
    a.sourceId = sourceId();
    a.assetId = assetId();
    a.filename = string(GridText::Filename);
    a.thumbChecksum = string(GridText::ThumbChecksum);
    // editedChecksum and originalChecksum stay out of grid RAM (#537); actions read them via
    // CatalogDb::getAsset on a worker thread.
    a.captureEpochMs = captureEpochMs;
    a.addedEpochMs = addedEpochMs;
    a.localDay = localDay;
    a.width = width;
    a.height = height;
    a.flags = flags & ~(FlagScreenshotName | FlagPngName);
    a.durationSec = durationSec;
    a.tzOffsetSec = tzOffsetSec();
    return a;
}

bool GridPhoto::operator==(const GridPhoto &o) const {
    return localDay == o.localDay && captureEpochMs == o.captureEpochMs && addedEpochMs == o.addedEpochMs
        && width == o.width && height == o.height && flags == o.flags && durationSec == o.durationSec
        && tzQuarterHours == o.tzQuarterHours && m_text->same(*this, *o.m_text, o);
}

bool gridOrderBefore(const GridPhoto &a, const GridPhoto &b) {
    if (a.localDay != b.localDay)
        return a.localDay > b.localDay;
    if (a.captureEpochMs != b.captureEpochMs)
        return a.captureEpochMs > b.captureEpochMs;
    return a.field(GridText::AssetId) > b.field(GridText::AssetId);
}

void GridPhotos::noteEditedChecksum(const GridAssetRow &row) {
    if (!row.editedChecksum.empty())
        editedHash ^= editedChecksumHash(row.sourceId, row.assetId, row.editedChecksum);
}

void GridPhotos::add(const GridAssetRow &row) {
    items.push_back(text.add(row));
    noteEditedChecksum(row);
}

void GridPhotos::add(const LightAsset &a) {
    const QByteArray sourceId = a.sourceId.toUtf8(), assetId = a.assetId.toUtf8(), filename = a.filename.toUtf8(),
                     thumb = a.thumbChecksum.toUtf8(), edited = a.editedChecksum.toUtf8();
    const auto view = [](const QByteArray &utf8) { return std::string_view(utf8.constData(), size_t(utf8.size())); };
    GridAssetRow r{{}, view(sourceId), view(assetId), view(filename), view(thumb), view(edited)};
    r.asset.captureEpochMs = a.captureEpochMs;
    r.asset.setAddedEpochMs(a.addedEpochMs);
    r.asset.localDay = a.localDay;
    r.asset.setSize(a.width, a.height);
    r.asset.flags = a.flags;
    r.asset.durationSec = a.durationSec;
    r.asset.setTzOffsetSec(a.tzOffsetSec);
    add(r);
}

void CatalogSnapshot::rebuildDays() {
    days.clear();
    if (nearbyFrom >= size())
        nearbyFrom = -1;
    const int partialEnd = nearbyFrom < 0 ? size() : nearbyFrom;
    if (partialFrom >= partialEnd)
        partialFrom = -1;
    const int n = ownCount();
    if (ranked && n > 0)
        days = {DayGroup{0, 0, n}};
    for (int i = 0; !ranked && i < n;) {
        int end = i + 1;
        while (end < n && items[end].localDay == items[i].localDay)
            ++end;
        days.push_back(DayGroup{items[i].localDay, i, end - i});
        i = end;
    }
    if (partialFrom >= 0)
        days.push_back(DayGroup{kPartialDay, partialFrom, partialEnd - partialFrom});
    if (nearbyFrom >= 0)
        days.push_back(DayGroup{kNearbyDay, nearbyFrom, size() - nearbyFrom});
    belowByDate.resize(size() - n);
    std::iota(belowByDate.begin(), belowByDate.end(), n);
    std::sort(belowByDate.begin(), belowByDate.end(), [this](int a, int b) { return gridOrderBefore(photo(a), photo(b)); });
}

void CatalogSnapshot::setSkeleton(const QVector<QPair<int, int>> &dayCounts) {
    days.clear();
    days.reserve(dayCounts.size());
    int total = 0;
    for (const auto &dc : dayCounts) {
        if (dc.second <= 0)
            continue;
        days.push_back(DayGroup{dc.first, total, dc.second});
        total += dc.second;
    }
    items.resize(total);
}

int CatalogSnapshot::dayOfAsset(int i) const {
    if (i < 0 || i >= items.size() || days.isEmpty())
        return -1;
    auto it = std::upper_bound(days.cbegin(), days.cend(), i,
                               [](int idx, const DayGroup &d) { return idx < d.first; });
    return int(it - days.cbegin()) - 1;
}

bool CatalogSnapshot::daysMonotonic() const {
    for (int d = 1; d < days.size(); ++d) {
        if (days[d].localDay >= days[d - 1].localDay)
            return false;
    }
    return true;
}

QSet<int> changedDays(const CatalogSnapshot &oldSnap, const CatalogSnapshot &newSnap,
                      bool *membershipChanged) {
    QSet<int> touched;
    bool membership = oldSnap.size() != newSnap.size();
    const auto &od = oldSnap.days;
    const auto &nd = newSnap.days;
    int i = 0, j = 0;
    while (i < od.size() || j < nd.size()) {
        if (j >= nd.size() || (i < od.size() && od[i].localDay > nd[j].localDay)) {
            touched.insert(od[i++].localDay);
            membership = true;
        } else if (i >= od.size() || nd[j].localDay > od[i].localDay) {
            touched.insert(nd[j++].localDay);
            membership = true;
        } else {
            const DayGroup &a = od[i++];
            const DayGroup &b = nd[j++];
            bool same = a.count == b.count;
            if (!same)
                membership = true;
            for (int k = 0; same && k < a.count; ++k) {
                if (oldSnap.photo(a.first + k) != newSnap.photo(b.first + k)) {
                    same = false;
                    if (!membership) {
                        for (int m = k; m < a.count; ++m) {
                            const GridPhoto om = oldSnap.photo(a.first + m);
                            const GridPhoto nm = newSnap.photo(b.first + m);
                            if (om.field(GridText::AssetId) != nm.field(GridText::AssetId)
                                || om.sourceId() != nm.sourceId()) {
                                membership = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (!same)
                touched.insert(a.localDay);
        }
    }
    if (membershipChanged)
        *membershipChanged = membership;
    return touched;
}

QVector<DayRun> dayRuns(const QVector<DayGroup> &oldDays, const QVector<DayGroup> &newDays, const QSet<int> &touched) {
    QVector<DayRun> runs;
    const int on = int(oldDays.size());
    const int nn = int(newDays.size());
    auto unchangedPair = [&](int i, int j) {
        return i < on && j < nn && oldDays[i].localDay == newDays[j].localDay
            && !touched.contains(oldDays[i].localDay);
    };
    int i = 0, j = 0;
    while (i < on || j < nn) {
        if (unchangedPair(i, j)) {
            ++i;
            ++j;
            continue;
        }
        DayRun run{i, i, j, j};
        while ((i < on || j < nn) && !unchangedPair(i, j)) {
            if (j >= nn || (i < on && oldDays[i].localDay > newDays[j].localDay))
                ++i; // day only in the old snapshot
            else if (i >= on || newDays[j].localDay > oldDays[i].localDay)
                ++j; // day only in the new snapshot
            else {
                ++i; // same day, different photos
                ++j;
            }
        }
        run.oldEnd = i;
        run.newEnd = j;
        runs.push_back(run);
    }
    return runs;
}

SnapshotPtr makeSnapshot(const CatalogSnapshot &from) {
    return SnapshotPtr(new CatalogSnapshot(from), freeSnapshot);
}

void setSnapshotFreedHook(void (*hook)()) {
    g_snapshotFreed.store(hook);
}

SnapshotPtr mergeInserted(const CatalogSnapshot &base, GridPhotos inserted, QSet<int> *touched) {
    std::sort(inserted.items.begin(), inserted.items.end(), [&](const GridAsset &a, const GridAsset &b) {
        return gridOrderBefore({a, inserted.text}, {b, inserted.text});
    });
    SnapshotPtr next = makeSnapshot();
    next->text = base.text;
    next->editedHash = base.editedHash;
    next->editedHashValid = base.editedHashValid;
    next->items.reserve(base.items.size() + inserted.items.size());
    int i = 0, j = 0;
    while (i < base.size() || j < inserted.size()) {
        if (j >= inserted.size() || (i < base.size() && !gridOrderBefore(inserted.photo(j), base.photo(i)))) {
            next->items.push_back(base.items[i++]);
        } else {
            if (touched)
                touched->insert(inserted.items[j].localDay);
            next->add(inserted.photo(j++).row());
        }
    }
    next->editedHash ^= inserted.editedHash;
    next->text.squeeze();
    next->loaded = next->size();
    next->maxRowid = base.maxRowid;
    next->revision = base.revision; // its other photos weren't read again
    next->rebuildDays();
    return next;
}

// With 0 for no such day.
static std::pair<int, int> dayRange(int firstDay, int lastDay) {
    return {firstDay > 0 ? firstDay : (lastDay > 0 ? 1 : INT_MIN), lastDay > 0 ? lastDay : INT_MAX};
}

// For photos taken from another snapshot: which of them are edited is known only for all of them.
static void noteCutFrom(const CatalogSnapshot &source, CatalogSnapshot *out) {
    out->editedHashValid = source.editedHashValid && out->size() == source.size();
    out->editedHash = out->size() == source.size() ? source.editedHash : 0;
}

SnapshotPtr sliceDays(const CatalogSnapshot &source, int firstDay, int lastDay) {
    SnapshotPtr out = makeSnapshot();
    out->maxRowid = source.maxRowid;
    if (!source.fullyLoaded() || !source.daysMonotonic() || source.days.isEmpty())
        return out;
    const auto [minDay, maxDay] = dayRange(firstDay, lastDay);
    if (minDay > maxDay)
        return out;
    const auto begin = std::lower_bound(source.days.cbegin(), source.days.cend(), maxDay,
                                        [](const DayGroup &g, int v) { return g.localDay > v; });
    const auto end = std::lower_bound(begin, source.days.cend(), minDay,
                                      [](const DayGroup &g, int v) { return g.localDay >= v; });
    if (begin == end)
        return out;
    const int firstAsset = begin->first;
    const int lastAsset = std::prev(end)->first + std::prev(end)->count;
    out->items.resize(lastAsset - firstAsset);
    std::copy(source.items.cbegin() + firstAsset, source.items.cbegin() + lastAsset, out->items.begin());
    out->text = source.text;
    out->days.reserve(int(end - begin));
    for (auto it = begin; it != end; ++it)
        out->days.push_back({it->localDay, it->first - firstAsset, it->count});
    out->loaded = out->size();
    out->revision = source.revision;
    noteCutFrom(source, out.get());
    return out;
}

SnapshotPtr pickHits(const CatalogSnapshot &library, const SearchHits &hits, int firstDay, int lastDay) {
    if (!library.fullyLoaded() || library.ranked || library.ownCount() < library.size() || (hits.ranked && hits.keys.size() > 0))
        return nullptr;
    SnapshotPtr out = makeSnapshot();
    out->text = library.text;
    out->maxRowid = library.maxRowid;
    const auto [minDay, maxDay] = dayRange(firstDay, lastDay);
    static const PhotoKeys kNone;
    const PhotoKeys &own = hits.keys, &partial = hits.partial ? hits.partial->keys : kNone, &around = hits.nearby ? hits.nearby->keys : kNone;
    const PhotoKeys::Lookup lookup(own), lookupPartial(partial), lookupAround(around);
    qsizetype found = 0, next = 0; // the hits are newest first too: mostly the next one
    const qsizetype belowCount = partial.size() + around.size();
    qsizetype foundBelow = 0;
    std::vector<int> below(size_t(belowCount), -1); // where each is in the library: the partial ones, then those around
    const auto findBelow = [&](std::string_view source, std::string_view id) {
        if (const qsizetype at = lookupPartial.find(source, id); at >= 0)
            return at;
        const qsizetype at = lookupAround.find(source, id);
        return at < 0 ? at : partial.size() + at;
    };
    for (qsizetype i = 0; i < library.items.size() && (found < own.size() || foundBelow < belowCount); ++i) {
        const GridPhoto photo = library.photo(int(i));
        const std::string_view source = photo.source(), id = photo.field(GridText::AssetId);
        const bool wanted = photo.localDay >= minDay && photo.localDay <= maxDay;
        if (const qsizetype at = found < own.size() ? lookup.find(source, id, next) : -1; at >= 0) {
            ++found;
            next = at + 1;
            if (wanted)
                out->items.push_back(library.items.at(i));
        } else if (const qsizetype to = foundBelow < belowCount ? findBelow(source, id) : -1; to >= 0) {
            ++foundBelow;
            if (wanted)
                below[size_t(to)] = int(i);
        }
    }
    if (found < own.size() || foundBelow < belowCount)
        return nullptr;
    out->ranked = hits.ranked;
    out->nearbyTown = hits.nearbyTown;
    const auto add = [&](qsizetype from, qsizetype to) {
        for (; from < to; ++from) {
            if (const int at = below[size_t(from)]; at >= 0)
                out->items.push_back(library.items.at(at));
        }
    };
    out->partialFrom = out->size();
    add(0, partial.size());
    out->nearbyFrom = out->size();
    add(partial.size(), belowCount);
    out->rebuildDays();
    out->loaded = out->size();
    out->revision = library.revision;
    noteCutFrom(library, out.get());
    return out;
}

} // namespace chitra
