// Dynamic, monitor- and window-aware tile & summary-card sizing for the gallery.
//
// Keeps a single pure implementation shared between QML layout bindings and unit tests.
// Relative user zoom factors (1.0 = dynamic Auto) adapt naturally across Hyprland tiling
// splits and monitors of different resolutions/DPR without storing raw column counts.

#pragma once

#include <QVariantMap>

namespace chitra::grid {

constexpr double kMinTileZoom = 0.15;
constexpr double kMaxTileZoom = 12.0;
constexpr int kMinColumns = 2;
constexpr int kMaxColumns = 24;
constexpr int kMinDecodePixels = 32;
constexpr int kMaxDecodePixels = 512;

// Adaptive tile chrome thresholds (logical px).
constexpr int kDenseChromeMaxPx = 71;   // < 72px: tight mosaic, minimal badges
constexpr int kCompactChromeMaxPx = 109; // 72..109px: icon-only media badge

struct Metrics {
    int baseTileWidth = 168;
    int columns = 5;
    int minColumns = kMinColumns;
    int maxColumns = kMaxColumns;
    int tileGap = 4;
    int tileRadius = 4;
    int tileSize = 160;
    int decodeBucketPx = 160;
    int settledDecodePx = 160;
    int chromeTier = 2; // 0 = dense, 1 = compact, 2 = full
};

struct MonthCardMetrics {
    int columns = 2;
    int cardWidth = 240;
    int cardHeight = 152;
    int gap = 10;
};

struct YearCardMetrics {
    int columns = 1;
    int cardWidth = 600;
    int cardHeight = 236;
    int gap = 14;
};

double clampZoom(double zoom);

// Dynamic baseline target width (logical px) for the current viewport and monitor.
int dynamicBaseTileWidth(bool dense, double usableWidth, double screenWidth, double dpr);

// Upper column bound keeping tiles legible (>= ~46px in All Photos, >= ~56px in Days).
int maxColumnsForWidth(bool dense, double usableWidth);

// Quantized physical decode bucket (96..512px) used while a zoom gesture or its animation
// runs so mid-gesture frames never thrash JPEG decodes or drop the thumbnail memory cache.
int decodeBucketForPixels(int physicalPixels);

// Exact physical decode size once a zoom settles, bounded to [kMinDecodePixels, kMaxDecodePixels]
// (Q39, #358) so resting tiles match their on-screen pixel size without overshooting memory.
int settledDecodePixelsForPixels(int physicalPixels);

// Complete grid metrics for the given viewport, monitor, mode, and relative zoom factor.
Metrics computeMetrics(bool dense, double usableWidth, double screenWidth, double dpr, double zoom);

// Next column count when stepping zoom in (dir > 0 -> larger tiles / fewer columns)
// or out (dir < 0 -> smaller tiles / more columns). Returns 0 when already at the limit.
int steppedColumns(int currentColumns, int dir, int minColumns, int maxColumns, int autoColumns = 0);

// Relative zoom factor that produces `columns` at the current viewport and monitor.
double zoomForColumns(bool dense, int columns, double usableWidth, double screenWidth, double dpr);

// Responsive card layout for compressed Months and Years views.
MonthCardMetrics computeMonthCards(double usableWidth, double screenWidth, double dpr);
YearCardMetrics computeYearCards(double usableWidth);

QVariantMap toVariantMap(const Metrics &m);
QVariantMap toVariantMap(const MonthCardMetrics &m);
QVariantMap toVariantMap(const YearCardMetrics &m);

} // namespace chitra::grid
