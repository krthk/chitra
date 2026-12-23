#include "catalogsnapshot.h"

#include <algorithm>
#include <cstring>

namespace chitra {

namespace {

std::string_view view(const QByteArray &utf8) {
    return std::string_view(utf8.constData(), size_t(utf8.size()));
}

} // namespace

std::string_view GridAsset::field(Field f) const {
    const char *p = text.constData();
    const char *end = p + text.size();
    for (int i = 0; i < int(f) && p < end; ++i) {
        const void *nul = std::memchr(p, '\0', size_t(end - p));
        if (!nul)
            return {};
        p = static_cast<const char *>(nul) + 1;
    }
    if (p >= end)
        return {};
    const void *nul = std::memchr(p, '\0', size_t(end - p));
    const char *stop = nul ? static_cast<const char *>(nul) : end;
    return std::string_view(p, size_t(stop - p));
}

QString GridAsset::string(Field f) const {
    const std::string_view v = field(f);
    return v.empty() ? QString() : QString::fromUtf8(v.data(), qsizetype(v.size()));
}

QString GridAsset::compositeKey() const {
    return sourceId() + QLatin1Char('|') + assetId();
}

bool GridAsset::hasKey(std::string_view sourceId, std::string_view assetId) const {
    return field(AssetId) == assetId && field(SourceId) == sourceId;
}

QByteArray GridAsset::packText(std::string_view sourceId, std::string_view assetId, std::string_view filename,
                               std::string_view thumbChecksum, std::string_view editedChecksum,
                               std::string_view originalChecksum) {
    const std::string_view parts[] = {sourceId, assetId, filename, thumbChecksum, editedChecksum, originalChecksum};
    qsizetype total = 0;
    for (const auto &p : parts)
        total += qsizetype(p.size()) + 1;
    QByteArray out(total, Qt::Uninitialized);
    char *w = out.data();
    for (const auto &p : parts) {
        if (!p.empty())
            std::memcpy(w, p.data(), p.size());
        w += p.size();
        *w++ = '\0';
    }
    return out;
}

GridAsset GridAsset::fromLightAsset(const LightAsset &a) {
    GridAsset g;
    g.text = packText(view(a.sourceId.toUtf8()), view(a.assetId.toUtf8()), view(a.filename.toUtf8()),
                      view(a.thumbChecksum.toUtf8()), view(a.editedChecksum.toUtf8()),
                      view(a.originalChecksum.toUtf8()));
    g.captureEpochMs = a.captureEpochMs;
    g.addedEpochMs = a.addedEpochMs;
    g.localDay = a.localDay;
    g.width = a.width;
    g.height = a.height;
    g.flags = a.flags;
    g.durationSec = a.durationSec;
    g.setTzOffsetSec(a.tzOffsetSec);
    return g;
}

LightAsset GridAsset::toLightAsset() const {
    LightAsset a;
    a.sourceId = sourceId();
    a.assetId = assetId();
    a.filename = string(Filename);
    a.thumbChecksum = string(ThumbChecksum);
    a.editedChecksum = string(EditedChecksum);
    a.originalChecksum = string(OriginalChecksum);
    a.captureEpochMs = captureEpochMs;
    a.addedEpochMs = addedEpochMs;
    a.localDay = localDay;
    a.width = width;
    a.height = height;
    a.flags = flags;
    a.durationSec = durationSec;
    a.tzOffsetSec = tzOffsetSec();
    return a;
}

bool GridAsset::operator==(const GridAsset &o) const {
    return localDay == o.localDay && captureEpochMs == o.captureEpochMs && addedEpochMs == o.addedEpochMs
        && width == o.width && height == o.height && flags == o.flags && durationSec == o.durationSec
        && tzQuarterHours == o.tzQuarterHours
        && text == o.text;
}

bool gridOrderBefore(const GridAsset &a, const GridAsset &b) {
    if (a.localDay != b.localDay)
        return a.localDay > b.localDay;
    if (a.captureEpochMs != b.captureEpochMs)
        return a.captureEpochMs > b.captureEpochMs;
    return a.field(GridAsset::AssetId) > b.field(GridAsset::AssetId);
}

void CatalogSnapshot::rebuildDays() {
    days.clear();
    const int n = int(items.size());
    if (ranked) {
        if (n > 0)
            days = {DayGroup{0, 0, n}};
        return;
    }
    for (int i = 0; i < n;) {
        int end = i + 1;
        while (end < n && items[end].localDay == items[i].localDay)
            ++end;
        days.push_back(DayGroup{items[i].localDay, i, end - i});
        i = end;
    }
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

QSet<int> changedDays(const CatalogSnapshot &oldSnap, const CatalogSnapshot &newSnap) {
    QSet<int> touched;
    const auto &od = oldSnap.days;
    const auto &nd = newSnap.days;
    int i = 0, j = 0;
    while (i < od.size() || j < nd.size()) {
        if (j >= nd.size() || (i < od.size() && od[i].localDay > nd[j].localDay)) {
            touched.insert(od[i++].localDay);
        } else if (i >= od.size() || nd[j].localDay > od[i].localDay) {
            touched.insert(nd[j++].localDay);
        } else {
            const DayGroup &a = od[i++];
            const DayGroup &b = nd[j++];
            bool same = a.count == b.count;
            for (int k = 0; same && k < a.count; ++k)
                same = oldSnap.items[a.first + k] == newSnap.items[b.first + k];
            if (!same)
                touched.insert(a.localDay);
        }
    }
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

SnapshotPtr mergeInserted(const CatalogSnapshot &base, QVector<GridAsset> inserted, QSet<int> *touched) {
    std::sort(inserted.begin(), inserted.end(), gridOrderBefore);
    auto next = std::make_shared<CatalogSnapshot>();
    next->items.reserve(base.items.size() + inserted.size());
    int i = 0, j = 0;
    while (i < base.items.size() || j < inserted.size()) {
        if (j >= inserted.size() || (i < base.items.size() && !gridOrderBefore(inserted[j], base.items[i]))) {
            next->items.push_back(base.items[i++]);
        } else {
            if (touched)
                touched->insert(inserted[j].localDay);
            next->items.push_back(std::move(inserted[j++]));
        }
    }
    next->loaded = int(next->items.size());
    next->maxRowid = base.maxRowid;
    next->rebuildDays();
    return next;
}

} // namespace chitra
