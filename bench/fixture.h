// Deterministic synthetic iCloud library for the bench harness (F0.1).
//
// Writes a catalog.db and a thumbnail/display cache that look like what
// chitra-sync leaves behind after a full crawl, without the network. Every
// asset gets its own catalog rows and cache_entries row, but those rows point
// at a small pool of pre-baked JPEGs, so a 300k library costs a few MB of
// images instead of 300k files.
//
// Not to be confused with the 25k scale fixture in tests/ui_tests_grid.cpp: that
// one is a correctness oracle (a local source whose known months carry known
// colours for pixel checks); this one is a realistic performance workload.

#pragma once

#include <QJsonObject>
#include <QString>
#include <QtGlobal>

namespace chitra::bench {

// Bump whenever the generated rows, the image pool or the schema they are
// written against change: bin/bench keys its fixture cache on this.
// v2: albums, an album folder and a Shared Albums source; Display P3 images like an iPhone's.
// v3: video runtimes (assets.duration_ms, migration 005).
constexpr int kFixtureVersion = 3;

constexpr int kDefaultAssetCount = 300000;
constexpr quint64 kDefaultSeed = 0xC417A2026ULL;

struct FixtureOptions {
    int assetCount = kDefaultAssetCount;
    quint64 seed = kDefaultSeed;
    QString dataDir;  // receives catalog.db (the app's XDG_DATA_HOME/chitra)
    QString cacheDir; // receives thumbs/ and display/ (the app's XDG_CACHE_HOME/chitra)
    int thumbVariantsPerAspect = 8;
    int displayCachedAssets = 256; // newest N visible assets get a cached display image
};

struct FixtureStats {
    int assets = 0;
    int visible = 0; // not hidden and not deleted: what the grid shows
    int videos = 0;
    int livePhotos = 0;
    int shared = 0;
    int favorites = 0;
    int edited = 0;
    int hidden = 0;
    int deleted = 0;
    int days = 0; // distinct capture-local days among visible assets
    int thumbPoolFiles = 0;
    int displayPoolFiles = 0;
    int displayEntries = 0;
    int albums = 0;            // user and shared albums (folders not counted)
    int albumMemberships = 0;  // album_assets rows
    int sharedAlbumAssets = 0; // photos only in Shared Albums: never in the library grid
    qint64 minCaptureMs = 0;
    qint64 maxCaptureMs = 0;
    QString contentHash; // SHA-256 over every generated row, for determinism checks

    QJsonObject toJson() const;
};

// Generates the library into opts.dataDir / opts.cacheDir (both must be empty
// or missing). Returns false and fills errorOut on failure.
bool generateFixture(const FixtureOptions &opts, FixtureStats *stats, QString *errorOut = nullptr);

} // namespace chitra::bench
