#include "autoindex.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QThread>

#include <algorithm>
#include <utility>

#include <sqlite3.h>

#include "indexjob.h"
#include "indexworker.h"

namespace chitra {

namespace {

// Larger images are asked for 50 at a time (cliindex.cpp), a few MB each: with less room than this for
// them, they would push out what the user opened.
constexpr qint64 kLargeImageRoom = 250'000'000;
// Milliseconds since 1970 that no use of the app has: an image downloaded for the index gets its time
// in seconds instead, which sorts it before all the user opened, and after older ones of its kind.
constexpr qint64 kLongAgoMs = 100'000'000'000;

const QString kSettledKey = QStringLiteral("index/settled");
const QString kSettledLevelKey = QStringLiteral("index/settled_level");
const QString kIntroducedKey = QStringLiteral("index/introduced");

QString settingsPath(const QString &dataDir) { return QDir(dataDir).filePath(QStringLiteral("settings.ini")); }

struct Reader {
    sqlite3 *db = nullptr;
    explicit Reader(const QString &path, int flags = SQLITE_OPEN_READONLY) {
        if (sqlite3_open_v2(QFile::encodeName(path).constData(), &db, flags, nullptr) != SQLITE_OK) {
            sqlite3_close_v2(db);
            db = nullptr;
            return;
        }
        sqlite3_busy_timeout(db, 5000);
    }
    ~Reader() { sqlite3_close_v2(db); }
    // False when it can't be read.
    bool rows(const char *sql, const std::function<void(sqlite3_stmt *)> &row) const {
        sqlite3_stmt *stmt = nullptr;
        if (!db || sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        int code;
        while ((code = sqlite3_step(stmt)) == SQLITE_ROW)
            row(stmt);
        sqlite3_finalize(stmt);
        return code == SQLITE_DONE;
    }
};

} // namespace

AutoIndex::AutoIndex(Host host, QObject *parent) : QObject(parent), m_host(std::move(host)) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
    m_pool.setThreadPriority(QThread::LowestPriority);
}

AutoIndex::~AutoIndex() {
    m_pool.waitForDone();
}

bool AutoIndex::onBattery(const QString &powerSupplies) {
    const auto read = [](const QDir &supply, const char *name) {
        QFile file(supply.filePath(QLatin1String(name)));
        return file.open(QIODevice::ReadOnly) ? file.readAll().trimmed() : QByteArray();
    };
    bool discharging = false;
    const QDir all(powerSupplies);
    for (const QString &name : all.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QDir supply(all.filePath(name));
        if (read(supply, "scope") == "Device")
            continue; // a mouse's
        if (read(supply, "type") != "Battery" && read(supply, "online") == "1")
            return false;
        discharging |= read(supply, "status") == "Discharging";
    }
    return discharging;
}

AutoIndex::Look AutoIndex::look(const IndexQuestion::Paths &paths, const QString &powerSupplies) {
    Look out;
    out.battery = onBattery(powerSupplies);
    const Reader catalog(QDir(paths.dataDir).filePath(QStringLiteral("catalog.db")));
    QByteArray seen = QCoreApplication::applicationVersion().toUtf8(); // another one may have other models
    seen += indexworker::hasIndex(paths.dataDir) ? "|index" : "|none";
    const auto note = [&](sqlite3_stmt *row) {
        for (int i = 0; i < sqlite3_column_count(row); ++i) {
            seen += '|';
            if (const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(row, i)))
                seen += text;
        }
    };
    bool images = false;
    // New and changed photos: the sidecar saves the token of the changes it has applied.
    const bool read = catalog.rows("SELECT MAX(rowid) FROM assets;", note)
        && catalog.rows("SELECT zone_name, sync_token, media_kinds_backfilled, media_kinds_backfill_rowid "
                        "FROM sync_zones ORDER BY source_id, zone_name;", note)
        // New images. Larger ones the user opened are left out: they rarely matter, and every one would count.
        && catalog.rows("SELECT tier, COUNT(*), MAX(rowid) FROM cache_entries WHERE tier IN ('thumb', 'preview') "
                        "GROUP BY tier;", [&](sqlite3_stmt *row) { images = true; note(row); });
    out.photos = read && images
        && catalog.rows("SELECT 1 FROM assets WHERE source_id = 'icloud' AND is_deleted = 0 AND is_hidden = 0 LIMIT 1;",
                        [&](sqlite3_stmt *) { images = false; }) && !images;
    catalog.rows(QByteArray("SELECT SUM(size_bytes) FROM cache_entries WHERE tier IN ('display', 'original', 'video') "
                            "AND last_access_epoch_ms > " + QByteArray::number(kLongAgoMs)).constData(),
                 [&](sqlite3_stmt *row) { out.ownLargeBytes = sqlite3_column_int64(row, 0); });
    out.fingerprint = QCryptographicHash::hash(seen, QCryptographicHash::Sha1).toHex();
    const QSettings settings(settingsPath(paths.dataDir), QSettings::IniFormat);
    out.settled = settings.value(kSettledKey).toByteArray();
    out.settledLevel = settings.value(kSettledLevelKey, -1).toInt();
    out.introduced = settings.value(kIntroducedKey).toBool();
    return out;
}

void AutoIndex::yieldImage(const QString &dbPath, const QString &sourceId, const QString &assetId, qint64 sinceMs) {
    const Reader catalog(dbPath, SQLITE_OPEN_READWRITE);
    sqlite3_stmt *stmt = nullptr;
    // Its key in the cache is that of its edited version, if it has one.
    if (!catalog.db
        || sqlite3_prepare_v2(catalog.db,
                              "UPDATE cache_entries SET last_access_epoch_ms = last_access_epoch_ms / 1000 "
                              "WHERE tier = 'display' AND last_access_epoch_ms >= ?3 AND cache_key IN (?1 || '|' || ?2, "
                              "(SELECT edited_checksum FROM assets WHERE source_id = ?1 AND asset_id = ?2));",
                              -1, &stmt, nullptr) != SQLITE_OK)
        return;
    const QByteArray source = sourceId.toUtf8(), asset = assetId.toUtf8();
    sqlite3_bind_text(stmt, 1, source.constData(), int(source.size()), SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, asset.constData(), int(asset.size()), SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 3, sinceMs);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void AutoIndex::setState(const QString &state) {
    m_state = state;
    if (state != QLatin1String("failed"))
        m_failure.clear();
    if (state != QLatin1String("working")) {
        m_left = 0;
        m_introducing = false;
    }
    emit changed();
}

void AutoIndex::setMode(const QString &mode) {
    if (mode == m_mode)
        return;
    m_mode = mode;
    if (m_stepping) {
        m_restart = true;
        m_host.job()->stop(); // ended() goes on from there
        return;
    }
    if (mode == QLatin1String("manual"))
        rest(QStringLiteral("off"));
    else if (m_state == QLatin1String("off"))
        setState(QStringLiteral("idle"));
    else
        emit changed();
    consider();
}

void AutoIndex::consider() {
    if (m_mode == QLatin1String("manual") || m_state == QLatin1String("stopped") || m_state == QLatin1String("failed"))
        return;
    if (m_busy) {
        m_again = true;
        return;
    }
    m_busy = true;
    m_noDownloads = false;
    m_lastStep.clear();
    begin();
}

void AutoIndex::doubt() {
    if (m_state == QLatin1String("idle") && !std::exchange(m_doubted, true)) {
        m_forced = true;
        consider();
    }
}

void AutoIndex::resume() {
    if (m_mode == QLatin1String("manual") || m_busy)
        return;
    m_forced = true;
    setState(QStringLiteral("idle"));
    consider();
}

void AutoIndex::stop() {
    if (m_stepping)
        m_host.job()->stop(); // ended() goes on from there
    else if (isWorking()) // between two steps
        rest(QStringLiteral("stopped"));
}

void AutoIndex::dismissIntroduction() {
    m_introducing = false;
    emit changed();
}

void AutoIndex::begin() {
    m_pool.start([this, paths = m_host.paths, supplies = m_host.powerSupplies] {
        const Look seen = look(paths, supplies);
        QMetaObject::invokeMethod(this, [this, seen] { looked(seen); }, Qt::QueuedConnection);
    });
}

void AutoIndex::looked(const Look &look) {
    if (!m_busy)
        return;
    m_look = look;
    m_introduced |= look.introduced;
    const bool downloads = downloadsPhotos() && !m_noDownloads && m_host.canDownload();
    const int level = !downloads ? Local : m_host.largeImageBudget() - look.ownLargeBytes < kLargeImageRoom ? Thumbnails : Everything;
    if (!look.photos || (!m_forced && look.settled == look.fingerprint && look.settledLevel >= level)) {
        rest(QStringLiteral("idle"));
        return;
    }
    if (look.battery && !m_forced) {
        rest(QStringLiteral("battery"));
        return;
    }
    IndexJob *job = m_host.job();
    if (!std::exchange(m_connected, true)) {
        connect(job, &IndexJob::planChanged, this, &AutoIndex::planned);
        connect(job, &IndexJob::ended, this, &AutoIndex::ended);
        connect(job, &IndexJob::abandoned, this, [this] {
            if (m_stepping)
                rest(QStringLiteral("idle"));
        });
    }
    if (job->isRunning()) { // the user's, from before the setting changed
        rest(QStringLiteral("idle"));
        return;
    }
    m_planning = true;
    job->check(QStringLiteral("all"));
}

void AutoIndex::planned() {
    if (!m_planning)
        return;
    IndexJob *job = m_host.job();
    const QVariantMap plan = job->plan();
    if (job->kind() != QLatin1String("all") || plan.isEmpty()) { // asked for something else since
        m_planning = false;
        rest(QStringLiteral("idle"));
        return;
    }
    if (!plan.value(QStringLiteral("ready")).toBool())
        return;
    m_planning = false;
    if (const QString problem = plan.value(QStringLiteral("problem")).toString(); !problem.isEmpty()) {
        rest(QStringLiteral("failed"), problem == QLatin1String("no-uv") ? QString() : tr("Looking at your photos didn’t work. The log says why."));
        return;
    }
    const bool setup = plan.value(QStringLiteral("setup")).toBool();
    const int faces = plan.value(QStringLiteral("faces")).toInt(), text = plan.value(QStringLiteral("text")).toInt();
    const bool wasLocal = m_lastStep == QLatin1String("local");
    if (setup && wasLocal) { // it ended well, and nothing came of it
        rest(QStringLiteral("failed"), tr("Looking at your photos didn’t work. The log says why."));
        return;
    }
    m_stuckFaces |= m_lastStep == QLatin1String("faces") && faces >= m_before;
    m_stuckText |= m_lastStep == QLatin1String("text") && text >= m_before;
    const bool downloads = downloadsPhotos() && !m_noDownloads && m_host.canDownload();
    const bool room = m_host.largeImageBudget() - m_look.ownLargeBytes >= kLargeImageRoom;
    const int wantFaces = downloads && !m_stuckFaces ? faces : 0;
    const int wantText = downloads && room && !m_stuckText ? text : 0;
    if (setup) {
        m_softwareBytes = plan.value(QStringLiteral("download")).toLongLong();
        m_gpuBytes = plan.value(QStringLiteral("gpuDownload")).toLongLong();
    }
    m_left = wantFaces + wantText;
    if (setup || (plan.value(QStringLiteral("local")).toBool() && !wasLocal)) {
        m_before = 0;
        step(QStringLiteral("local"), 0);
    } else if (wantFaces > 0) {
        m_before = faces;
        step(QStringLiteral("faces"), std::min(wantFaces, indexworker::kFetchThumbnailsLimit));
    } else if (wantText > 0) {
        m_before = text;
        step(QStringLiteral("text"), std::min(wantText, indexworker::kFetchLimit));
    } else {
        // Nothing left that can be done now: not asked again until something changes.
        const int level = !downloads ? Local : !room ? Thumbnails : Everything;
        m_pool.start([path = settingsPath(m_host.paths.dataDir), fingerprint = m_look.fingerprint, level] {
            QSettings settings(path, QSettings::IniFormat);
            settings.setValue(kSettledKey, fingerprint);
            settings.setValue(kSettledLevelKey, level);
        });
        rest(QStringLiteral("idle"));
    }
}

void AutoIndex::step(const QString &kind, int fetch) {
    m_lastStep = kind;
    m_stepping = true;
    if (!m_host.job()->startStep(kind, fetch)) {
        m_stepping = false;
        rest(QStringLiteral("idle"));
        return;
    }
    if (!std::exchange(m_introduced, true)) {
        m_introducing = true;
        m_pool.start([path = settingsPath(m_host.paths.dataDir)] {
            QSettings(path, QSettings::IniFormat).setValue(kIntroducedKey, true);
        });
    }
    setState(QStringLiteral("working"));
}

void AutoIndex::ended(const QString &message, bool failed) {
    if (!std::exchange(m_stepping, false))
        return;
    IndexJob *job = m_host.job();
    if (std::exchange(m_restart, false)) {
        rest(m_mode == QLatin1String("manual") ? QStringLiteral("off") : QStringLiteral("idle"));
        consider();
        return;
    }
    if (job->wasStopped()) {
        rest(QStringLiteral("stopped"));
        return;
    }
    if (job->errorCode() == QLatin1String("locked")) { // `chitra index` runs in a terminal: it does the work
        rest(QStringLiteral("idle"));
        return;
    }
    if (failed && !job->succeeded()) {
        rest(QStringLiteral("failed"), message);
        return;
    }
    m_noDownloads |= failed; // it did what it could without them
    begin();
}

void AutoIndex::rest(const QString &state, const QString &failure) {
    m_busy = false;
    m_planning = false;
    m_stepping = false;
    m_forced = false;
    m_failure = failure;
    setState(state);
    if (std::exchange(m_again, false))
        consider();
}

} // namespace chitra
