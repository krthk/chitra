#include "heropicker.h"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace chitra {

namespace {

bool startsWithCaseInsensitive(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size())
        return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) != std::tolower(static_cast<unsigned char>(prefix[i])))
            return false;
    }
    return true;
}

bool endsWithCaseInsensitive(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size())
        return false;
    const size_t off = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) != std::tolower(static_cast<unsigned char>(suffix[i])))
            return false;
    }
    return true;
}

struct Candidate {
    int flatIndex = -1;
    int day = 0;
    int month = 0;
    int score = 0;
    int heroScore = 0;
    qint64 captureEpochMs = 0;
};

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

    // Pass 1: distinct months (for Year) or distinct days (for Month).
    for (const Candidate &c : sorted) {
        if (picked.size() >= maxCount)
            break;
        if (bucketTaken(spreadByMonth ? c.month : c.day, spreadByMonth))
            continue;
        picked.push_back(c);
    }

    // Pass 2 (Year cards with < maxCount months): distinct days.
    if (spreadByMonth && picked.size() < maxCount) {
        for (const Candidate &c : sorted) {
            if (picked.size() >= maxCount)
                break;
            if (alreadyPicked(c.flatIndex) || bucketTaken(c.day, false))
                continue;
            picked.push_back(c);
        }
    }

    // Pass 3: fill any remaining slots with next highest-scoring items.
    if (picked.size() < maxCount) {
        for (const Candidate &c : sorted) {
            if (picked.size() >= maxCount)
                break;
            if (alreadyPicked(c.flatIndex))
                continue;
            picked.push_back(c);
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

int scoreHeroAsset(const GridAsset &asset, int dayCount, bool preferLandscape) {
    if (!asset.isLoaded())
        return -100000;

    int score = 0;
    if (asset.isFavorite())
        score += 500;
    if (asset.isEdited())
        score += 260;
    if (asset.isLivePhoto())
        score += 180;
    if (asset.isVideo())
        score -= 220;
    if (asset.isShared())
        score += 35;

    const std::string_view fname = asset.field(GridAsset::Filename);
    if (!fname.empty()) {
        if (startsWithCaseInsensitive(fname, "screenshot")
            || startsWithCaseInsensitive(fname, "screen shot")
            || startsWithCaseInsensitive(fname, "rpreplay")) {
            score -= 300;
        }
        if (endsWithCaseInsensitive(fname, ".png") && !asset.isLivePhoto())
            score -= 260;
    }

    if (asset.width > 0 && asset.height > 0) {
        const int longEdge = std::max(asset.width, asset.height);
        const int shortEdge = std::min(asset.width, asset.height);
        const double aspect = double(longEdge) / double(shortEdge);
        if (longEdge < 800)
            score -= 180;
        if (aspect > 2.05) {
            score -= 160;
        } else if (preferLandscape && asset.width > asset.height && aspect >= 1.15 && aspect <= 1.85) {
            score += 70;
        } else if (aspect <= 1.85) {
            score += 25;
        }
    }

    score += std::min(120, std::max(0, dayCount) * 4);
    return score;
}

QVector<int> pickYearHeroes(const CatalogSnapshot &snap, int year, int maxCount) {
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
            c.score = scoreHeroAsset(a, it->count, false);
            c.heroScore = scoreHeroAsset(a, it->count, true);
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

QVector<int> pickMonthHeroes(const CatalogSnapshot &snap, int year, int month, int maxCount) {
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
            c.score = scoreHeroAsset(a, it->count, false);
            c.heroScore = scoreHeroAsset(a, it->count, true);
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
