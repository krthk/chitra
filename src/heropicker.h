// Which photo stands for a group (#843): the covers of the search shelf, the map, and Years and Months go by one
// score, coverScore(). It has what the catalog knows (favorites, edits, Live Photos, busy days, orientation; likely
// screenshots, tiny downloads and videos count against a photo) and what the image index says of its looks (PhotoLook).
//
// For the cards of Years and Months, which show several, the picks here are spread across distinct months (Year cards)
// or days (Month cards) to avoid bursts.

#pragma once

#include <QVector>

#include <vector>

#include "catalogsnapshot.h"

namespace chitra {

// What is known of a photo that may be a cover. What isn't stays as made, and counts for nothing.
struct CoverFacts {
    quint8 flags = FlagNone; // AssetFlag, also from coverFlags()
    int width = 0;
    int height = 0;
    int dayCount = 0; // how many photos of its day there are among those to pick from
    bool preferLandscape = false;
    bool forPlace = false; // the cover of a place, and not of a time
    PhotoLook look = {};
};
// The higher, the better a cover; of equals the newest is taken.
int coverScore(const CoverFacts &photo);
// Below this a photo shouldn't be a cover: a receipt, a screenshot, a blur. An ordinary one has at least 25, a video -200.
constexpr int kPoorCover = -200;
// What assets.media_kinds says that counts for a cover, where the filename and the size aren't read.
quint8 coverFlags(int mediaKinds);

// The same for a photo of the grid; far below any other while it isn't loaded.
int scoreHeroAsset(const GridAsset &asset, int dayCount, bool preferLandscape, const PhotoLook &look = {});

// `looks`: of each photo in the snapshot, by its flat index (IndexReader::readLooks()); null: not known. A photo with
// a poor score is picked only when there are too few others, wherever these are from.

// Picks up to maxCount representative flat indices from `year`, preferring one per
// distinct month first (then distinct days, then remaining top scores). Slot 0 favors
// a wide landscape hero when available.
QVector<int> pickYearHeroes(const CatalogSnapshot &snap, int year, int maxCount = 5,
                            const std::vector<PhotoLook> *looks = nullptr);

// Picks up to maxCount representative flat indices from `(year, month)`, preferring one
// per distinct day first (then remaining top scores). Slot 0 favors a wide landscape hero.
QVector<int> pickMonthHeroes(const CatalogSnapshot &snap, int year, int month, int maxCount = 3,
                             const std::vector<PhotoLook> *looks = nullptr);

} // namespace chitra
