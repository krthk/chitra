// Browser-style back/forward history of where the user has been (views, photos, the map).
//
// Entries describe a place, not how to get there: the view and its filter, the grid's
// position by photo identity, the open photo, the map's viewport. The current entry is
// refreshed each time the user leaves it, so scrolling, focus moves and viewer steps update
// it in place instead of adding steps. Session-only: nothing is written to disk.
#pragma once

#include <QString>
#include <QVector>

#include <optional>

#include "photorowmodel.h"
#include "searchquery.h"
#include "types.h"

namespace chitra {

struct NavEntry {
    QString view = QStringLiteral("all"); // all | favorites | album | search | map
    QString sourceId;
    QString albumSourceId;
    QString albumId;
    QString albumTitle;
    SearchResultPtr search; // of the search view
    QString granularity = QStringLiteral("days");

    // Grid position: the photo at the top of the grid (Days/All) and the focused photo, by
    // identity so photos synced in above them don't shift where Back lands.
    AssetLocator top;
    int topInDay = -1;        // its place among the photos of its day, for while they load
    bool topIsHeader = false; // the heading of its day is at the top
    qreal topOffset = 0;      // how far that row was scrolled past the top, in pixels
    AssetLocator focus;
    // The date at the top of Years/Months.
    int topYear = 0;
    int topMonth = 0;

    // The open photo. From the grid, ←/→ walk the grid again once it has loaded; from Places,
    // they walk the same list of photos it was opened with.
    QVector<LightAsset> viewerAssets;
    int viewerIndex = -1;
    bool viewerInGrid = false;
    AssetLocator viewer;

    // Places viewport.
    bool hasMapViewport = false;
    double mapLat = 0.0;
    double mapLon = 0.0;
    double mapZoom = 0.0;

    // Reached by a link that left the photo's context (Show on map): the UI offers the way back.
    bool jump = false;

    bool viewerOpen() const { return viewerIndex >= 0 && viewerIndex < viewerAssets.size(); }
    bool sameView(const NavEntry &o) const {
        return view == o.view && sourceId == o.sourceId && albumSourceId == o.albumSourceId
            && albumId == o.albumId && search == o.search;
    }
};

class NavHistory {
public:
    static constexpr int kMaxEntries = 50;

    bool canGoBack() const { return m_index > 0; }
    bool canGoForward() const { return m_index >= 0 && m_index + 1 < m_entries.size(); }
    int size() const { return int(m_entries.size()); }
    int index() const { return m_index; }
    const NavEntry *current() const { return m_index >= 0 ? &m_entries.at(m_index) : nullptr; }
    const NavEntry *previous(int steps = 1) const { return m_index >= steps ? &m_entries.at(m_index - steps) : nullptr; }

    // Leaves `leaving` (the place as it is now) for `arriving`: drops any forward steps.
    void navigate(NavEntry leaving, NavEntry arriving);
    // Saves `leaving` as the current place and steps back or forward; nullopt at either end.
    std::optional<NavEntry> back(NavEntry leaving);
    std::optional<NavEntry> forward(NavEntry leaving);
    // Removes a deleted asset from any saved viewer lists so Back/Forward cannot reopen it.
    void pruneAsset(const QString &compositeKey);

private:
    void storeCurrent(NavEntry leaving);

    QVector<NavEntry> m_entries;
    int m_index = -1;
};

} // namespace chitra
