#include "bestmatches.h"

#include <algorithm>
#include <utility>

namespace chitra {

QList<qsizetype> confirmedPlaces(const QList<Likely> &first) {
    QList<qsizetype> byLikely;
    for (qsizetype place = 0; place < first.size(); ++place) {
        if (isConfirmed(first[place])) // the others come after these by p, so they change nobody's place
            byLikely << place;
    }
    std::stable_sort(byLikely.begin(), byLikely.end(), [&](qsizetype a, qsizetype b) { return *first[a] > *first[b]; });
    std::vector<std::pair<qsizetype, qsizetype>> order; // the sum of both places, and the one in the list
    for (qsizetype i = 0; i < byLikely.size(); ++i)
        order.emplace_back(byLikely[i] + i, byLikely[i]);
    std::sort(order.begin(), order.end());
    QList<qsizetype> out;
    for (const auto &[sum, place] : order)
        out << place;
    return out;
}

} // namespace chitra
