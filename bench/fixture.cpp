#include "fixture.h"

#include <QColor>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QImage>
#include <QPainter>
#include <QScopeGuard>
#include <QSet>
#include <QVector>

#include <algorithm>
#include <cmath>

#include <sqlite3.h>

#include "catalogdb.h"

namespace chitra::bench {

namespace {

// splitmix64: tiny, fast, and identical on every platform and compiler, unlike
// the std:: distributions.
class Rng {
public:
    explicit Rng(quint64 seed) : m_state(seed) {}
    quint64 next() {
        quint64 z = (m_state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    double unit() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }
    int below(int n) { return static_cast<int>(next() % static_cast<quint64>(n)); }
    bool chance(double p) { return unit() < p; }

private:
    quint64 m_state;
};

struct Aspect {
    const char *name;
    int width;
    int height;
    int imageWeight;
    int videoWeight;
};

// Rough mix of an iPhone library: mostly 4:3 photos (more portrait than
// landscape), screenshots, a few squares, panoramas and DSLR-ish 3:2 shots;
// videos are 16:9 either way up.
constexpr Aspect kAspects[] = {
    {"4x3", 4032, 3024, 28, 0},
    {"3x4", 3024, 4032, 34, 0},
    {"16x9", 3840, 2160, 5, 55},
    {"9x16", 2160, 3840, 4, 45},
    {"screen", 1179, 2556, 10, 0},
    {"1x1", 3024, 3024, 6, 0},
    {"3x2", 6000, 4000, 5, 0},
    {"pano", 12000, 3000, 3, 0},
};
constexpr int kAspectCount = int(sizeof(kAspects) / sizeof(kAspects[0]));

constexpr double kVideoShare = 0.08;
constexpr double kSharedShare = 0.18;
constexpr double kFavoriteShare = 0.03;
constexpr double kEditedShare = 0.08;
constexpr double kHiddenShare = 0.004;
constexpr double kDeletedShare = 0.004;
constexpr double kLivePhotoShare = 0.45; // of HEIC camera photos
constexpr double kTravelEventShare = 0.08;
constexpr int kThumbLongEdge = 480;
constexpr int kDisplayLongEdge = 2048;
const char *const kSharedZone = "SharedSync-7C1F0A2B-4D3E-4F5A-9B8C-1D2E3F4A5B6C";

// The library spans 2012-01-01 .. 2026-06-01 UTC: fixed, so the fixture never
// depends on the day it was generated.
constexpr qint64 kDayMs = 86400000LL;
constexpr qint64 kStartMs = 1325376000000LL;
constexpr qint64 kEndMs = 1780272000000LL;

// Days since 1970-01-01 -> civil date (Howard Hinnant's algorithm).
void civilFromDays(qint64 z, int *y, int *m, int *d) {
    z += 719468;
    const qint64 era = (z >= 0 ? z : z - 146096) / 146097;
    const qint64 doe = z - era * 146097;
    const qint64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const qint64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const qint64 mp = (5 * doy + 2) / 153;
    *d = int(doy - (153 * mp + 2) / 5 + 1);
    *m = int(mp < 10 ? mp + 3 : mp - 9);
    *y = int(yoe + era * 400 + (*m <= 2 ? 1 : 0));
}

qint64 floorDiv(qint64 a, qint64 b) {
    return (a >= 0) ? a / b : -((-a + b - 1) / b);
}

// Same result as chitra_sync.db.compute_local_day.
int localDayFor(qint64 captureMs, int tzOffsetSec) {
    int y = 0, m = 0, d = 0;
    civilFromDays(floorDiv(captureMs + qint64(tzOffsetSec) * 1000, kDayMs), &y, &m, &d);
    return y * 10000 + m * 100 + d;
}

QString randomId(Rng &rng, int len = 28) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    QString out(len, Qt::Uninitialized);
    out[0] = QLatin1Char('A'); // CloudKit record names and checksums start with 'A'
    for (int i = 1; i < len; ++i)
        out[i] = QLatin1Char(alphabet[rng.below(62)]);
    return out;
}

int pickAspect(Rng &rng, bool video) {
    int total = 0;
    for (const Aspect &a : kAspects)
        total += video ? a.videoWeight : a.imageWeight;
    int r = rng.below(total);
    for (int i = 0; i < kAspectCount; ++i) {
        r -= video ? kAspects[i].videoWeight : kAspects[i].imageWeight;
        if (r < 0)
            return i;
    }
    return 0;
}

struct GenAsset {
    QString assetId;
    QString masterId;
    QString zone;
    QString filename;
    QString thumbChecksum;
    QString originalChecksum;
    QString editedChecksum;
    qint64 captureMs = 0;
    qint64 addedMs = 0;
    int tzOffset = 0;
    int localDay = 0;
    int aspect = 0;
    int thumbVariant = 0;
    bool video = false;
    bool live = false;
    bool favorite = false;
    bool hidden = false;
    bool deleted = false;
};

// Photos come in events (a day out, a trip, a birthday), not uniformly: pick
// a day weighted towards recent years, then a heavy-tailed burst of shots.
QVector<GenAsset> generateAssets(Rng &rng, int count) {
    QVector<GenAsset> out;
    out.reserve(count);
    const qint64 totalDays = (kEndMs - kStartMs) / kDayMs;
    int counter = 1000;

    while (out.size() < count) {
        qint64 dayIndex = 0;
        while (true) {
            dayIndex = qint64(rng.unit() * double(totalDays));
            const double yearsIn = double(dayIndex) / 365.25;
            const double weight = (1.0 + 0.5 * yearsIn) / (1.0 + 0.5 * 14.5);
            if (rng.unit() < weight)
                break;
        }
        const qint64 dayStartUtc = kStartMs + dayIndex * kDayMs;
        int y = 0, mon = 0, d = 0;
        civilFromDays(dayStartUtc / kDayMs, &y, &mon, &d);

        // Home is Central European time; some events happen while travelling.
        int tz = (mon >= 4 && mon <= 10) ? 7200 : 3600;
        if (rng.chance(kTravelEventShare)) {
            static const int travel[] = {-28800, -18000, 0, 19800, 28800, 32400, 36000};
            tz = travel[rng.below(int(sizeof(travel) / sizeof(travel[0])))];
        }

        int size = rng.chance(0.25) ? 1 + rng.below(3) : int(std::exp(rng.unit() * std::log(160.0)));
        size = qBound(1, size, count - int(out.size()));
        qint64 t = dayStartUtc - qint64(tz) * 1000 + qint64(8 * 3600 + rng.below(13 * 3600)) * 1000;
        const bool sharedEvent = rng.chance(kSharedShare);

        for (int k = 0; k < size; ++k) {
            GenAsset a;
            a.video = rng.chance(kVideoShare);
            a.aspect = pickAspect(rng, a.video);
            a.thumbVariant = rng.below(1 << 16);
            a.captureMs = t;
            a.tzOffset = tz;
            a.localDay = localDayFor(t, tz);
            a.addedMs = qMin(kEndMs, t + qint64(30 + rng.below(3 * 86400)) * 1000);
            a.zone = (sharedEvent && rng.chance(0.85)) ? QString::fromLatin1(kSharedZone) : QStringLiteral("PrimarySync");
            a.assetId = randomId(rng);
            a.masterId = randomId(rng);
            a.thumbChecksum = randomId(rng);
            a.originalChecksum = randomId(rng);
            a.favorite = rng.chance(kFavoriteShare);
            a.hidden = rng.chance(kHiddenShare);
            a.deleted = rng.chance(kDeletedShare);
            if (rng.chance(kEditedShare))
                a.editedChecksum = randomId(rng);

            const bool screenshot = qstrcmp(kAspects[a.aspect].name, "screen") == 0;
            const bool heicEra = y >= 2017;
            ++counter;
            if (a.video) {
                a.filename = QStringLiteral("IMG_%1.MOV").arg(counter % 10000, 4, 10, QLatin1Char('0'));
            } else if (screenshot) {
                a.filename = QStringLiteral("IMG_%1.PNG").arg(counter % 10000, 4, 10, QLatin1Char('0'));
            } else {
                a.filename = QStringLiteral("IMG_%1.%2").arg(counter % 10000, 4, 10, QLatin1Char('0'))
                                 .arg(heicEra ? QStringLiteral("HEIC") : QStringLiteral("JPG"));
                a.live = heicEra && rng.chance(kLivePhotoShare);
            }
            out.push_back(std::move(a));

            // Bursts are a second apart, the rest a few seconds to minutes.
            t += rng.chance(0.15) ? 1000 : qint64(5 + rng.below(600)) * 1000;
        }
    }
    return out;
}

// A photo-ish JPEG: sky/ground gradient, a few soft shapes and sensor noise,
// so decoding costs about what a real thumbnail does.
QImage makePhoto(int w, int h, Rng &rng) {
    QImage img(w, h, QImage::Format_RGB32);
    const QColor top = QColor::fromHsv(rng.below(360), 60 + rng.below(120), 140 + rng.below(110));
    const QColor bottom = QColor::fromHsv(rng.below(360), 80 + rng.below(150), 40 + rng.below(120));
    {
        QPainter p(&img);
        QLinearGradient g(0, 0, 0, h);
        g.setColorAt(0, top);
        g.setColorAt(1, bottom);
        p.fillRect(img.rect(), g);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        const int shapes = 6 + rng.below(10);
        for (int i = 0; i < shapes; ++i) {
            QColor c = QColor::fromHsv(rng.below(360), rng.below(256), rng.below(256));
            c.setAlpha(80 + rng.below(150));
            p.setBrush(c);
            const int sw = w / 10 + rng.below(qMax(1, w / 3));
            const int sh = h / 10 + rng.below(qMax(1, h / 3));
            const int sx = rng.below(qMax(1, w)) - sw / 2;
            const int sy = rng.below(qMax(1, h)) - sh / 2;
            if (rng.chance(0.5))
                p.drawEllipse(sx, sy, sw, sh);
            else
                p.drawRoundedRect(sx, sy, sw, sh, 8, 8);
        }
    }
    for (int yy = 0; yy < h; ++yy) {
        auto *line = reinterpret_cast<QRgb *>(img.scanLine(yy));
        for (int xx = 0; xx < w; ++xx) {
            const int n = int(rng.next() & 31) - 16;
            const QRgb px = line[xx];
            line[xx] = qRgb(qBound(0, qRed(px) + n, 255), qBound(0, qGreen(px) + n, 255), qBound(0, qBlue(px) + n, 255));
        }
    }
    return img;
}

QSize scaledToLongEdge(int w, int h, int longEdge) {
    if (w >= h)
        return QSize(longEdge, qMax(1, int(std::lround(double(longEdge) * h / w))));
    return QSize(qMax(1, int(std::lround(double(longEdge) * w / h))), longEdge);
}

bool exec(sqlite3 *db, const char *sql, QString *errorOut) {
    char *err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) == SQLITE_OK)
        return true;
    if (errorOut)
        *errorOut = QString::fromUtf8(err ? err : "sqlite error");
    sqlite3_free(err);
    return false;
}

class Stmt {
public:
    Stmt(sqlite3 *db, const char *sql) { sqlite3_prepare_v2(db, sql, -1, &m_stmt, nullptr); }
    ~Stmt() { sqlite3_finalize(m_stmt); }
    bool ok() const { return m_stmt != nullptr; }
    Stmt &text(int i, const QString &s) {
        const QByteArray b = s.toUtf8();
        sqlite3_bind_text(m_stmt, i, b.constData(), b.size(), SQLITE_TRANSIENT);
        return *this;
    }
    Stmt &integer(int i, qint64 v) {
        sqlite3_bind_int64(m_stmt, i, v);
        return *this;
    }
    bool step() {
        const int rc = sqlite3_step(m_stmt);
        sqlite3_reset(m_stmt);
        return rc == SQLITE_DONE;
    }

private:
    sqlite3_stmt *m_stmt = nullptr;
};

} // namespace

QJsonObject FixtureStats::toJson() const {
    return QJsonObject{
        {QStringLiteral("fixture_version"), kFixtureVersion},
        {QStringLiteral("assets"), assets},
        {QStringLiteral("visible"), visible},
        {QStringLiteral("videos"), videos},
        {QStringLiteral("live_photos"), livePhotos},
        {QStringLiteral("shared"), shared},
        {QStringLiteral("favorites"), favorites},
        {QStringLiteral("edited"), edited},
        {QStringLiteral("hidden"), hidden},
        {QStringLiteral("deleted"), deleted},
        {QStringLiteral("days"), days},
        {QStringLiteral("thumb_pool_files"), thumbPoolFiles},
        {QStringLiteral("display_pool_files"), displayPoolFiles},
        {QStringLiteral("display_entries"), displayEntries},
        {QStringLiteral("min_capture_ms"), double(minCaptureMs)},
        {QStringLiteral("max_capture_ms"), double(maxCaptureMs)},
        {QStringLiteral("content_hash"), contentHash},
    };
}

bool generateFixture(const FixtureOptions &opts, FixtureStats *stats, QString *errorOut) {
    auto fail = [errorOut](const QString &msg) {
        if (errorOut)
            *errorOut = msg;
        return false;
    };
    if (opts.assetCount <= 0 || opts.dataDir.isEmpty() || opts.cacheDir.isEmpty())
        return fail(QStringLiteral("assetCount, dataDir and cacheDir are required"));
    const QString dbPath = QDir(opts.dataDir).filePath(QStringLiteral("catalog.db"));
    if (QFileInfo::exists(dbPath))
        return fail(QStringLiteral("%1 already exists").arg(dbPath));

    Rng rng(opts.seed);
    QVector<GenAsset> assets = generateAssets(rng, opts.assetCount);
    // The grid's order (CatalogDb::loadLightAssets), so "newest N" below matches what the app shows first.
    std::sort(assets.begin(), assets.end(), [](const GenAsset &a, const GenAsset &b) {
        if (a.localDay != b.localDay)
            return a.localDay > b.localDay;
        if (a.captureMs != b.captureMs)
            return a.captureMs > b.captureMs;
        return a.assetId > b.assetId;
    });

    // Pre-baked image pool: per aspect class, a few thumbnail variants and one display image.
    const int variants = qMax(1, opts.thumbVariantsPerAspect);
    QVector<QStringList> thumbRel(kAspectCount);
    QVector<QVector<qint64>> thumbSize(kAspectCount);
    QVector<QString> displayRel(kAspectCount);
    QVector<qint64> displaySize(kAspectCount);
    Rng imgRng(opts.seed ^ 0xA5A5A5A5ULL);
    const QDir cacheRoot(opts.cacheDir);
    if (!cacheRoot.mkpath(QStringLiteral("thumbs/pool")) || !cacheRoot.mkpath(QStringLiteral("display/pool")))
        return fail(QStringLiteral("Cannot create cache pool under %1").arg(opts.cacheDir));
    for (int ai = 0; ai < kAspectCount; ++ai) {
        const Aspect &asp = kAspects[ai];
        const QSize ts = scaledToLongEdge(asp.width, asp.height, kThumbLongEdge);
        for (int v = 0; v < variants; ++v) {
            const QString rel = QStringLiteral("thumbs/pool/%1-%2.jpg").arg(QLatin1String(asp.name)).arg(v);
            const QString abs = cacheRoot.filePath(rel);
            if (!makePhoto(ts.width(), ts.height(), imgRng).save(abs, "JPEG", 85))
                return fail(QStringLiteral("Cannot write %1").arg(abs));
            thumbRel[ai].push_back(rel);
            thumbSize[ai].push_back(QFileInfo(abs).size());
        }
        const QSize ds = scaledToLongEdge(asp.width, asp.height, kDisplayLongEdge);
        const QString rel = QStringLiteral("display/pool/%1.jpg").arg(QLatin1String(asp.name));
        const QString abs = cacheRoot.filePath(rel);
        if (!makePhoto(ds.width(), ds.height(), imgRng).save(abs, "JPEG", 88))
            return fail(QStringLiteral("Cannot write %1").arg(abs));
        displayRel[ai] = rel;
        displaySize[ai] = QFileInfo(abs).size();
    }

    // Let the app create the schema (and, later, run its migrations) so the
    // fixture always matches what CatalogDb expects.
    {
        CatalogDb schema(dbPath);
        QString err;
        if (!schema.open(&err))
            return fail(err);
    }

    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(dbPath.toUtf8().constData(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return fail(QStringLiteral("Cannot open %1").arg(dbPath));
    }
    auto closeDb = qScopeGuard([&db] { sqlite3_close(db); });
    QString err;
    if (!exec(db, "PRAGMA synchronous = OFF; BEGIN;", &err))
        return fail(err);

    Stmt master(db,
                "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, "
                "original_checksum, thumb_checksum, medium_checksum, resources_json, is_deleted) "
                "VALUES ('icloud', ?1, ?2, ?3, ?4, ?5, ?6, ?7, '', '{}', 0);");
    Stmt asset(db,
               "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, tz_offset_sec, "
               "local_day, added_epoch_ms, is_favorite, is_hidden, is_deleted, is_live_photo, has_adjustments, "
               "edited_checksum, local_path) "
               "VALUES ('icloud', ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, '');");
    Stmt cache(db,
               "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
               "VALUES (?1, ?2, ?3, ?4, ?5);");
    if (!master.ok() || !asset.ok() || !cache.ok())
        return fail(QString::fromUtf8(sqlite3_errmsg(db)));

    FixtureStats s;
    s.thumbPoolFiles = kAspectCount * variants;
    s.displayPoolFiles = kAspectCount;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    QSet<int> days;
    int displayLeft = qMax(0, opts.displayCachedAssets);
    s.minCaptureMs = assets.isEmpty() ? 0 : assets.last().captureMs;
    s.maxCaptureMs = 0;

    for (const GenAsset &a : assets) {
        const Aspect &asp = kAspects[a.aspect];
        const int variant = a.thumbVariant % variants;
        const QString thumbPath = thumbRel[a.aspect][variant];
        master.text(1, a.masterId).text(2, a.filename)
            .text(3, a.video ? QStringLiteral("video") : QStringLiteral("image"))
            .integer(4, asp.width).integer(5, asp.height)
            .text(6, a.originalChecksum).text(7, a.thumbChecksum);
        asset.text(1, a.assetId).text(2, a.zone).text(3, a.masterId)
            .integer(4, a.captureMs).integer(5, a.tzOffset).integer(6, a.localDay).integer(7, a.addedMs)
            .integer(8, a.favorite).integer(9, a.hidden).integer(10, a.deleted).integer(11, a.live)
            .integer(12, !a.editedChecksum.isEmpty()).text(13, a.editedChecksum);
        cache.text(1, a.thumbChecksum).text(2, QStringLiteral("thumb")).text(3, thumbPath)
            .integer(4, thumbSize[a.aspect][variant]).integer(5, kEndMs);
        if (!master.step() || !asset.step() || !cache.step())
            return fail(QString::fromUtf8(sqlite3_errmsg(db)));

        const bool visible = !a.hidden && !a.deleted;
        if (visible && displayLeft > 0) {
            // Same key the image provider looks up for the display tier.
            const QString key = a.editedChecksum.isEmpty() ? QStringLiteral("icloud|") + a.assetId : a.editedChecksum;
            cache.text(1, key).text(2, QStringLiteral("display")).text(3, displayRel[a.aspect])
                .integer(4, displaySize[a.aspect]).integer(5, kEndMs);
            if (!cache.step())
                return fail(QString::fromUtf8(sqlite3_errmsg(db)));
            --displayLeft;
            ++s.displayEntries;
        }

        hash.addData(QStringLiteral("%1|%2|%3|%4|%5|%6|%7|%8|%9|%10|%11|%12|%13|%14|%15|%16|%17\n")
                         .arg(a.assetId, a.masterId, a.zone, a.filename, a.thumbChecksum, a.originalChecksum,
                              a.editedChecksum, thumbPath)
                         .arg(a.captureMs).arg(a.addedMs).arg(a.tzOffset).arg(a.localDay)
                         .arg(int(a.video)).arg(int(a.live)).arg(int(a.favorite)).arg(int(a.hidden))
                         .arg(int(a.deleted))
                         .toUtf8());

        ++s.assets;
        s.videos += a.video;
        s.livePhotos += a.live;
        s.shared += a.zone != QLatin1String("PrimarySync");
        s.favorites += a.favorite;
        s.edited += !a.editedChecksum.isEmpty();
        s.hidden += a.hidden;
        s.deleted += a.deleted;
        if (visible) {
            ++s.visible;
            days.insert(a.localDay);
        }
        s.minCaptureMs = qMin(s.minCaptureMs, a.captureMs);
        s.maxCaptureMs = qMax(s.maxCaptureMs, a.captureMs);
    }
    s.days = days.size();

    {
        Stmt zone(db,
                  "INSERT INTO sync_zones (source_id, zone_name, sync_token, total_remote_count, "
                  "initial_crawl_done, last_sync_epoch_ms) VALUES ('icloud', ?1, 'bench-token', ?2, 1, ?3);");
        Stmt source(db,
                    "INSERT OR REPLACE INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms) "
                    "VALUES ('icloud', 'icloud', 'iCloud Photos', '{}', 0);");
        if (!zone.ok() || !source.ok())
            return fail(QString::fromUtf8(sqlite3_errmsg(db)));
        if (!zone.text(1, QStringLiteral("PrimarySync")).integer(2, s.assets - s.shared).integer(3, kEndMs).step()
            || !zone.text(1, QString::fromLatin1(kSharedZone)).integer(2, s.shared).integer(3, kEndMs).step()
            || !source.step()) {
            return fail(QString::fromUtf8(sqlite3_errmsg(db)));
        }
    }
    if (!exec(db, "COMMIT; PRAGMA wal_checkpoint(TRUNCATE);", &err))
        return fail(err);

    s.contentHash = QString::fromLatin1(hash.result().toHex());
    if (stats)
        *stats = s;
    return true;
}

} // namespace chitra::bench
