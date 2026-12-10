// Smart, zero-allocation hero photo selection for Years and Months compressed views.
// Ranks loaded GridAssets using in-RAM signals (favorites, edits, Live Photos, event-day
// density, orientation) while demoting likely screenshots, tiny downloads and videos, and
// spreads picks across distinct months (Year cards) or days (Month cards) to avoid bursts.

#pragma once

#include <QVector>

#include "catalogsnapshot.h"

namespace chitra {

// Deterministic quality score for a single loaded asset. Higher is better.
int scoreHeroAsset(const GridAsset &asset, int dayCount, bool preferLandscape);

// Picks up to maxCount representative flat indices from `year`, preferring one per
// distinct month first (then distinct days, then remaining top scores). Slot 0 favors
// a wide landscape hero when available.
QVector<int> pickYearHeroes(const CatalogSnapshot &snap, int year, int maxCount = 5);

// Picks up to maxCount representative flat indices from `(year, month)`, preferring one
// per distinct day first (then remaining top scores). Slot 0 favors a wide landscape hero.
QVector<int> pickMonthHeroes(const CatalogSnapshot &snap, int year, int month, int maxCount = 3);

} // namespace chitra
