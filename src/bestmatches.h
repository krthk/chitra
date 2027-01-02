// The best matches of a description (#994): what the reader, a second model, says of the first photos of the ranked list,
// and the order that gives. A photo it confirms moves to the front; none is ever left out. Pure functions, for
// `chitra search --check` and SearchController.

#pragma once

#include <QList>

#include <optional>
#include <vector>

namespace chitra {

constexpr int kCheckedPhotos = 20; // the first ones of the list: about a second's work
constexpr double kConfirmedFrom = 0.5; // between no and yes

// How likely a photo answers the question, 0 to 1. None: it wasn't asked about, or couldn't be looked at.
using Likely = std::optional<double>;

inline bool isConfirmed(const Likely &p) { return p && *p >= kConfirmedFrom; }

// The places in the list, from 0, of the confirmed photos, best first: by their place in the list
// and by p together, as each alone is wrong at times. On a tie the list decides.
QList<qsizetype> confirmedPlaces(const QList<Likely> &list);

// The list with the photos at `places` first, in that order, and then the others as they were.
template <typename Photo>
QList<Photo> confirmedFirst(const QList<Photo> &list, const QList<qsizetype> &places) {
    QList<Photo> out;
    out.reserve(list.size());
    std::vector<bool> moved(size_t(list.size()));
    for (const qsizetype place : places) {
        out << list.at(place);
        moved[size_t(place)] = true;
    }
    for (qsizetype place = 0; place < list.size(); ++place) {
        if (!moved[size_t(place)])
            out << list.at(place);
    }
    return out;
}

} // namespace chitra
