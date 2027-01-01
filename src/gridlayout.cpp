#include "gridlayout.h"

#include <QtGlobal>

#include <algorithm>
#include <cmath>

namespace chitra::grid {

namespace {

// The column counts zoom steps move between. Strictly increasing, so opposite steps are exact
// inverses and live pinch handoffs never oscillate across asymmetric step sizes.
constexpr int kColumnLadder[] = {2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 14, 16, 19, 22, 24};

double safeScreenWidth(double screenWidth) {
    return (std::isfinite(screenWidth) && screenWidth > 0.0) ? screenWidth : 1920.0;
}

double safeDpr(double dpr) {
    return (std::isfinite(dpr) && dpr > 0.0) ? dpr : 1.0;
}

// Two of the smallest tiles. Any wider, and the tiles of a narrow pane run under the timeline.
constexpr double kMinUsableWidth = 96.0;

double safeUsableWidth(double usableWidth) {
    return std::isfinite(usableWidth) ? std::max(kMinUsableWidth, usableWidth) : kMinUsableWidth;
}

} // namespace

double clampZoom(double zoom) {
    if (!std::isfinite(zoom) || zoom <= 0.0)
        return 1.0;
    return qBound(kMinTileZoom, zoom, kMaxTileZoom);
}

int dynamicBaseTileWidth(bool dense, double usableWidth, double screenWidth, double dpr) {
    const double u = safeUsableWidth(usableWidth);
    const double scr = safeScreenWidth(screenWidth);
    const double scale = safeDpr(dpr);

    // At standard desktop/laptop logical widths (<= 1920px), stay faithful to Chitra's
    // 168px (Days) / 112px (All Photos) baseline. On higher-resolution wide monitors
    // (1440p / 4K@1.5x / 3440p ultrawide) and wide viewports, scale smoothly upward so
    // large displays show comfortable tiles instead of 18-24 tiny ones.
    const double monitorFactor = qBound(1.0, 1.0 + qMax(0.0, (scr - 1920.0) / 1520.0) * 0.34, 1.38);
    const double vpFactor = qBound(1.0, 1.0 + qMax(0.0, (u - 1440.0) / 1800.0) * 0.22, 1.22);
    const double combined = 0.55 * monitorFactor + 0.45 * vpFactor;
    const double refBase = dense ? 112.0 : 168.0;
    const double dprNudge = scale >= 1.75 ? 0.96 : 1.0;
    return qMax(64, int(std::lround(refBase * combined * dprNudge)));
}

int maxColumnsForWidth(bool dense, double usableWidth) {
    const double u = safeUsableWidth(usableWidth);
    const double minTilePx = dense ? 46.0 : 56.0;
    const int fit = qBound(kMinColumns, int(std::floor((u + 2.0) / (minTilePx + 2.0))), kMaxColumns);
    // End on a zoom-step rung: a densest count between two rungs (17, between 16 and 19)
    // adds a last step that changes the tiles by a few pixels and reads as a dead key press.
    int rung = kMinColumns;
    for (const int candidate : kColumnLadder) {
        if (candidate <= fit)
            rung = candidate;
    }
    return rung;
}

int decodeBucketForPixels(int physicalPixels) {
    // Stepped ~1.25x buckets capped at Apple's ~512px grid thumbnail resolution.
    // Thresholds stay within ~4px of each bucket so tiles decode at native sharpness
    // without shrinking the decoded-thumbnail cache below the visible tile size.
    static constexpr int kThresholds[] = {98, 132, 166, 212, 262, 328, 424};
    static constexpr int kBuckets[] = {96, 128, 160, 208, 256, 320, 416, kMaxDecodePixels};
    const int px = qMax(1, physicalPixels);
    for (int i = 0; i < int(sizeof(kThresholds) / sizeof(kThresholds[0])); ++i) {
        if (px <= kThresholds[i])
            return kBuckets[i];
    }
    return kBuckets[sizeof(kBuckets) / sizeof(kBuckets[0]) - 1];
}

int settledDecodePixelsForPixels(int physicalPixels) {
    return qBound(kMinDecodePixels, physicalPixels, kMaxDecodePixels);
}

int minColumnsForWidth(int baseTileWidth, double usableWidth, int maxColumns) {
    const double u = safeUsableWidth(usableWidth);
    const double maxTile = std::max(36.0, double(qMax(1, baseTileWidth)) * kMaxTileZoom);
    const int minFit = int(std::floor(u / maxTile));
    return qBound(kMinColumns, minFit, qMax(kMinColumns, maxColumns));
}

Metrics computeMetrics(bool dense, double usableWidth, double screenWidth, double dpr, double zoom, int heldColumns) {
    Metrics m;
    const double u = safeUsableWidth(usableWidth);
    const double scale = safeDpr(dpr);
    const double z = clampZoom(zoom);

    m.baseTileWidth = dynamicBaseTileWidth(dense, u, screenWidth, scale);
    m.maxColumns = maxColumnsForWidth(dense, u);
    m.minColumns = minColumnsForWidth(m.baseTileWidth, u, m.maxColumns);

    const double targetTile = std::max(36.0, double(m.baseTileWidth) * z);
    const int rawCols = int(std::floor(u / targetTile));
    m.columns = heldColumns > 0 ? heldColumns : qBound(m.minColumns, rawCols, m.maxColumns);

    const double approxTile = u / double(m.columns);
    m.tileGap = approxTile < 72.0 ? 2 : (approxTile < 110.0 ? 3 : (approxTile > 260.0 ? 6 : 4));
    m.tileRadius = approxTile < 64.0 ? 2 : (approxTile < 105.0 ? 3 : 4);
    m.tileSize = qMax(24, int(std::floor((u - double(m.tileGap) * double(m.columns - 1)) / double(m.columns))));
    m.chromeTier = m.tileSize <= kDenseChromeMaxPx ? 0 : (m.tileSize <= kCompactChromeMaxPx ? 1 : 2);
    const int physicalTilePx = int(std::ceil(double(m.tileSize) * scale));
    m.decodeBucketPx = decodeBucketForPixels(physicalTilePx);
    m.settledDecodePx = settledDecodePixelsForPixels(physicalTilePx);
    return m;
}

int steppedColumns(int currentColumns, int dir, int minColumns, int maxColumns, int autoColumns) {
    // One strictly-increasing ladder so opposite steps (+ / -) are exact inverses and live
    // pinch handoffs never oscillate across asymmetric step sizes. Auto's count is a rung
    // too, so stepping away from Auto and back lands on it exactly.
    const int lo = qMax(1, minColumns);
    const int hi = qMax(lo, maxColumns);
    const int cur = currentColumns; // can be outside them while a width change holds the columns
    if (dir == 0 || (dir > 0 && cur <= lo) || (dir < 0 && cur >= hi))
        return 0;
    // Zoom in (dir > 0): the nearest rung below, i.e. larger tiles; zoom out: the nearest above.
    int best = dir > 0 ? lo : hi;
    const auto consider = [&](int rung) {
        if (rung < lo || rung > hi)
            return;
        if (dir > 0 && rung < cur && rung > best)
            best = rung;
        if (dir < 0 && rung > cur && rung < best)
            best = rung;
    };
    for (const int rung : kColumnLadder)
        consider(rung);
    consider(autoColumns);
    return best;
}

double zoomForColumns(bool dense, int columns, double usableWidth, double screenWidth, double dpr) {
    const double u = safeUsableWidth(usableWidth);
    const int base = dynamicBaseTileWidth(dense, u, screenWidth, dpr);
    const int maxCols = maxColumnsForWidth(dense, u);
    const int minCols = minColumnsForWidth(base, u, maxCols);
    const int cols = qBound(minCols, columns, maxCols);
    // Auto's own count is Auto, not a custom factor that only happens to match it today.
    if (cols == computeMetrics(dense, u, screenWidth, dpr, 1.0).columns)
        return 1.0;
    // Aim for the middle of the floor-interval [cols, cols + 1) so computeMetrics()
    // reliably round-trips back to `cols` with floating-point headroom.
    const double targetTile = u / (double(cols) + 0.5);
    return clampZoom(targetTile / double(qMax(1, base)));
}

MonthCardMetrics computeMonthCards(double usableWidth, double screenWidth, double dpr) {
    MonthCardMetrics m;
    const double u = std::max(280.0, safeUsableWidth(usableWidth));
    const double scr = safeScreenWidth(screenWidth);
    const double scale = safeDpr(dpr);

    const double monitorFactor = qBound(0.92, 0.85 + scr / 6000.0, 1.30);
    const double dprNudge = scale >= 1.75 ? 0.96 : 1.0;
    const double targetCardW = 248.0 * monitorFactor * dprNudge;

    m.gap = 10;
    const int minCols = u < 360.0 ? 1 : 2;
    m.columns = qBound(minCols, int(std::floor((u + m.gap) / targetCardW)), 8);
    m.cardWidth = qMax(120, int(std::floor((u - double(m.gap) * double(m.columns - 1)) / double(m.columns))));
    // Aspect-proportional height so wide screens never flatten cards into narrow strips.
    m.cardHeight = qBound(142, int(std::lround(double(m.cardWidth) * 0.62)), 300);
    return m;
}

YearCardMetrics computeYearCards(double usableWidth) {
    // Window width only: a year card's size follows the space it has, not the monitor.
    YearCardMetrics m;
    const double u = std::max(280.0, safeUsableWidth(usableWidth));

    m.gap = 14;
    // Scale from 1 -> 2 -> 3 -> 4 columns across wide and ultrawide windows so year cards
    // stay well-proportioned instead of stretching into wide ribbons.
    m.columns = u >= 2900.0 ? 4 : (u >= 2000.0 ? 3 : (u >= 1040.0 ? 2 : 1));
    m.cardWidth = qMax(240, int(std::floor((u - double(m.gap) * double(m.columns - 1)) / double(m.columns))));
    if (m.columns == 1)
        m.cardHeight = qBound(210, int(std::lround(double(m.cardWidth) * 0.28)), 260);
    else
        m.cardHeight = qBound(210, int(std::lround(double(m.cardWidth) * 0.44)), 380);
    return m;
}

QVariantMap toVariantMap(const Metrics &m) {
    return {
        {QStringLiteral("baseTileWidth"), m.baseTileWidth},
        {QStringLiteral("columns"), m.columns},
        {QStringLiteral("minColumns"), m.minColumns},
        {QStringLiteral("maxColumns"), m.maxColumns},
        {QStringLiteral("tileGap"), m.tileGap},
        {QStringLiteral("tileRadius"), m.tileRadius},
        {QStringLiteral("tileSize"), m.tileSize},
        {QStringLiteral("decodeBucketPx"), m.decodeBucketPx},
        {QStringLiteral("settledDecodePx"), m.settledDecodePx},
        {QStringLiteral("chromeTier"), m.chromeTier},
    };
}

QVariantMap toVariantMap(const MonthCardMetrics &m) {
    return {
        {QStringLiteral("columns"), m.columns},
        {QStringLiteral("cardWidth"), m.cardWidth},
        {QStringLiteral("cardHeight"), m.cardHeight},
        {QStringLiteral("gap"), m.gap},
    };
}

QVariantMap toVariantMap(const YearCardMetrics &m) {
    return {
        {QStringLiteral("columns"), m.columns},
        {QStringLiteral("cardWidth"), m.cardWidth},
        {QStringLiteral("cardHeight"), m.cardHeight},
        {QStringLiteral("gap"), m.gap},
    };
}

} // namespace chitra::grid
