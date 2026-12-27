#include "heropicker.h"

#include <algorithm>

namespace chitra {

namespace {

// Below this a photo shouldn't be a cover: a receipt, a screenshot, a blur. An ordinary one has at least 25, a video -200.
constexpr int kPoor = -200;

struct Candidate {
    int flatIndex = -1;
    int day = 0;
    int month = 0;
    int score = 0;
    int heroScore = 0;
    qint64 captureEpochMs = 0;
};

PhotoLook lookOf(const std::vector<PhotoLook> *looks, int flatIndex) {
    return looks && size_t(flatIndex) < looks->size() ? (*looks)[size_t(flatIndex)] : PhotoLook();
}

bool betterCandidate(const Candidate &a, const Candidate &b, bool forHeroSlot) {
    const int sa = forHeroSlot ? a.heroScore : a.score;
    const int sb = forHeroSlot ? b.heroScore : b.score;
    if (sa != sb)
        return sa > sb;
    if (a.captureEpochMs != b.captureEpochMs)
        return a.captureEpochMs > b.captureEpochMs;
    return a.flatIndex < b.flatIndex;
}

QVector<int> selectSpread(const QVector<Candidate> &all, int maxCount, bool spreadByMonth) {
    if (all.isEmpty() || maxCount <= 0)
        return {};

    // First, pick the strongest candidate per primary bucket (month for Year cards, day for Month cards).
    QVector<Candidate> sorted = all;
    std::sort(sorted.begin(), sorted.end(), [](const Candidate &a, const Candidate &b) {
        return betterCandidate(a, b, false);
    });

    QVector<Candidate> picked;
    picked.reserve(maxCount);

    auto alreadyPicked = [&picked](int flatIndex) {
        for (const Candidate &p : picked) {
            if (p.flatIndex == flatIndex)
                return true;
        }
        return false;
    };

    auto bucketTaken = [&picked](int value, bool byMonth) {
        for (const Candidate &p : picked) {
            if ((byMonth ? p.month : p.day) == value)
                return true;
        }
        return false;
    };

    // The poor ones come only after all of these passes have had the others: rather two photos of one month than
    // the receipt that is the only one of another.
    const auto poor = std::partition_point(sorted.cbegin(), sorted.cend(), [](const Candidate &c) { return c.score >= kPoor; });
    for (const auto end : {poor, sorted.cend()}) {
        // Pass 1: distinct months (for Year) or distinct days (for Month).
        for (auto c = sorted.cbegin(); c != end && picked.size() < maxCount; ++c) {
            if (!bucketTaken(spreadByMonth ? c->month : c->day, spreadByMonth))
                picked.push_back(*c);
        }
        // Pass 2 (Year cards with < maxCount months): distinct days.
        for (auto c = sorted.cbegin(); spreadByMonth && c != end && picked.size() < maxCount; ++c) {
            if (!bucketTaken(c->day, false))
                picked.push_back(*c);
        }
        // Pass 3: fill any remaining slots with next highest-scoring items.
        for (auto c = sorted.cbegin(); c != end && picked.size() < maxCount; ++c) {
            if (!alreadyPicked(c->flatIndex))
                picked.push_back(*c);
        }
    }

    // Promote the best landscape-friendly candidate to slot 0 (the wide hero frame).
    int bestHeroIdx = 0;
    for (int i = 1; i < picked.size(); ++i) {
        if (betterCandidate(picked[i], picked[bestHeroIdx], true))
            bestHeroIdx = i;
    }
    if (bestHeroIdx > 0)
        std::swap(picked[0], picked[bestHeroIdx]);

    QVector<int> out;
    out.reserve(picked.size());
    for (const Candidate &c : picked)
        out.push_back(c.flatIndex);
    return out;
}

} // namespace

quint8 coverFlags(int mediaKinds) {
    return quint8((mediaKinds & MediaVideo ? FlagVideo : FlagNone) | (mediaKinds & MediaLive ? FlagLivePhoto : FlagNone)
                  | (mediaKinds & MediaScreenshot ? FlagScreenshotName : FlagNone)
                  | (mediaKinds & MediaPanorama ? FlagPanorama : FlagNone));
}

int coverScore(const CoverFacts &photo) {
    const bool live = photo.flags & FlagLivePhoto;
    int score = photo.look.look;
    if (photo.forPlace)
        score += photo.look.place;
    if (photo.flags & FlagFavorite)
        score += 500;
    if (photo.flags & FlagEdited)
        score += 260;
    if (live)
        score += 180;
    if (photo.flags & FlagVideo)
        score -= 220;
    if (photo.flags & FlagShared)
        score += 35;

    if (photo.flags & FlagScreenshotName)
        score -= 300;
    if ((photo.flags & FlagPngName) && !live)
        score -= 260;

    bool wide = photo.flags & FlagPanorama;
    if (photo.width > 0 && photo.height > 0) {
        const int longEdge = std::max(photo.width, photo.height);
        const int shortEdge = std::min(photo.width, photo.height);
        const double aspect = double(longEdge) / double(shortEdge);
        if (longEdge < 800)
            score -= 180;
        if (aspect > 2.05)
            wide = true;
        else if (photo.preferLandscape && photo.width > photo.height && aspect >= 1.15 && aspect <= 1.85)
            score += 70;
        else if (aspect <= 1.85)
            score += 25;
    }
    if (wide)
        score -= 160;

    return score + std::min(120, std::max(0, photo.dayCount) * 4);
}

int scoreHeroAsset(const GridAsset &asset, int dayCount, bool preferLandscape, const PhotoLook &look) {
    if (!asset.isLoaded())
        return -100000;
    return coverScore({asset.flags, asset.width, asset.height, dayCount, preferLandscape, false, look});
}

QVector<int> pickYearHeroes(const CatalogSnapshot &snap, int year, int maxCount, const std::vector<PhotoLook> *looks) {
    if (snap.days.isEmpty() || snap.loaded <= 0 || maxCount <= 0)
        return {};

    // snap.days is strictly decreasing by localDay: binary search the year range.
    const int maxDay = year > 0 ? year * 10000 + 1231 : 0;
    const int minDay = year > 0 ? year * 10000 : 0;
    auto it = std::lower_bound(snap.days.cbegin(), snap.days.cend(), maxDay,
                               [](const DayGroup &d, int target) { return d.localDay > target; });

    QVector<Candidate> candidates;
    for (; it != snap.days.cend() && it->localDay >= minDay; ++it) {
        if (it->localDay / 10000 != year)
            continue;
        const int month = (it->localDay / 100) % 100;
        const int end = std::min(it->first + it->count, snap.loaded);
        if (it->first >= end)
            continue;

        // Keep at most the top 2 candidates per day to stay fast even on 1,000-photo days.
        Candidate best1, best2;
        for (int idx = it->first; idx < end; ++idx) {
            const GridAsset &a = snap.items.at(idx);
            if (!a.isLoaded())
                continue;
            Candidate c;
            c.flatIndex = idx;
            c.day = it->localDay;
            c.month = month;
            const PhotoLook look = lookOf(looks, idx);
            c.score = scoreHeroAsset(a, it->count, false, look);
            c.heroScore = scoreHeroAsset(a, it->count, true, look);
            c.captureEpochMs = a.captureEpochMs;
            if (best1.flatIndex < 0 || betterCandidate(c, best1, false)) {
                best2 = best1;
                best1 = c;
            } else if (best2.flatIndex < 0 || betterCandidate(c, best2, false)) {
                best2 = c;
            }
        }
        if (best1.flatIndex >= 0)
            candidates.push_back(best1);
        if (best2.flatIndex >= 0)
            candidates.push_back(best2);
    }

    return selectSpread(candidates, maxCount, true);
}

QVector<int> pickMonthHeroes(const CatalogSnapshot &snap, int year, int month, int maxCount, const std::vector<PhotoLook> *looks) {
    if (snap.days.isEmpty() || snap.loaded <= 0 || maxCount <= 0)
        return {};

    const int ym = year * 100 + month;
    const int maxDay = ym * 100 + 31;
    const int minDay = ym * 100;
    auto it = std::lower_bound(snap.days.cbegin(), snap.days.cend(), maxDay,
                               [](const DayGroup &d, int target) { return d.localDay > target; });

    QVector<Candidate> candidates;
    for (; it != snap.days.cend() && it->localDay >= minDay; ++it) {
        if (it->localDay / 100 != ym)
            continue;
        const int end = std::min(it->first + it->count, snap.loaded);
        if (it->first >= end)
            continue;

        // Keep up to maxCount candidates per day in case the month only has 1-2 active days.
        QVector<Candidate> dayTop;
        dayTop.reserve(std::min(end - it->first, maxCount));
        for (int idx = it->first; idx < end; ++idx) {
            const GridAsset &a = snap.items.at(idx);
            if (!a.isLoaded())
                continue;
            Candidate c;
            c.flatIndex = idx;
            c.day = it->localDay;
            c.month = month;
            const PhotoLook look = lookOf(looks, idx);
            c.score = scoreHeroAsset(a, it->count, false, look);
            c.heroScore = scoreHeroAsset(a, it->count, true, look);
            c.captureEpochMs = a.captureEpochMs;

            if (dayTop.size() < maxCount) {
                dayTop.push_back(c);
                std::sort(dayTop.begin(), dayTop.end(), [](const Candidate &x, const Candidate &y) {
                    return betterCandidate(x, y, false);
                });
            } else if (betterCandidate(c, dayTop.last(), false)) {
                dayTop.last() = c;
                std::sort(dayTop.begin(), dayTop.end(), [](const Candidate &x, const Candidate &y) {
                    return betterCandidate(x, y, false);
                });
            }
        }
        for (const Candidate &c : dayTop)
            candidates.push_back(c);
    }

    return selectSpread(candidates, maxCount, false);
}

} // namespace chitra
