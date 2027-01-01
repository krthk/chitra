#include "autoindex.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QThread>

#include <algorithm>
#include <utility>

#include "buildinfo.h"
#include "indexjob.h"
#include "indexreader.h"
#include "indexworker.h"
#include "sqlstatement.h"

namespace chitra {

namespace {

// Larger images are asked for 50 at a time (cliindex.cpp), a few MB each: with less room than this for
// them, they would push out what the user opened.
constexpr qint64 kLargeImageRoom = 250'000'000;
// Fewer thumbnails than this aren't worth a run.
constexpr int kFewThumbnails = 100;
// On battery it goes on gently (#841), until less than this is left: percent.
constexpr int kLowBattery = 20;
// Milliseconds since 1970 that no use of the app has: an image downloaded for the index gets its time
// in seconds instead, which sorts it before all the user opened, and after older ones of its kind.
constexpr qint64 kLongAgoMs = 100'000'000'000;

const QString kSettledKey = QStringLiteral("index/settled");
const QString kSettledLevelKey = QStringLiteral("index/settled_level");
const QString kWaitingKey = QStringLiteral("index/waiting");
const QString kIntroducedKey = QStringLiteral("index/introduced");

QString settingsPath(const QString &dataDir) { return QDir(dataDir).filePath(QStringLiteral("settings.ini")); }

// False when it can't be read.
bool forEach(const SqlConnection &catalog, const char *sql, const std::function<void(const SqlStatement &)> &row) {
    SqlStatement rows(catalog.db, sql);
    while (rows.next())
        row(rows);
    return rows.done();
}

} // namespace

AutoIndex::AutoIndex(Host host, QObject *parent) : QObject(parent), m_host(std::move(host)) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
    m_pool.setThreadPriority(QThread::LowestPriority);
    if (m_host.takeOver)
        m_pool.start(m_host.takeOver); // whatever the setting is by now
}

AutoIndex::~AutoIndex() {
    m_pool.waitForDone();
    if (const auto then = std::exchange(m_whenAlone, nullptr))
        then();
}

AutoIndex::Power AutoIndex::power(const QString &powerSupplies) {
    const auto read = [](const QDir &supply, const char *name) {
        QFile file(supply.filePath(QLatin1String(name)));
        return file.open(QIODevice::ReadOnly) ? file.readAll().trimmed() : QByteArray();
    };
    bool discharging = false;
    int charge = -1; // of the fullest: a laptop with two empties one after the other
    const QDir all(powerSupplies);
    for (const QString &name : all.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QDir supply(all.filePath(name));
        if (read(supply, "scope") == "Device")
            continue; // a mouse's
        if (read(supply, "type") != "Battery" && read(supply, "online") == "1")
            return Power::Mains;
        discharging |= read(supply, "status") == "Discharging";
        if (const QByteArray percent = read(supply, "capacity"); !percent.isEmpty())
            charge = std::max(charge, percent.toInt());
    }
    return !discharging ? Power::Mains : charge < kLowBattery ? Power::Low : Power::Battery;
}

AutoIndex::Look AutoIndex::look(const IndexQuestion::Paths &paths, const QString &powerSupplies) {
    Look out;
    out.power = power(powerSupplies);
    const SqlConnection catalog(QDir(paths.dataDir).filePath(QStringLiteral("catalog.db")), SQLITE_OPEN_READONLY);
    // Another build may have other models, or look at the photos here in another way.
    QByteArray seen = buildVersion().toUtf8();
    seen += indexworker::hasIndex(paths.dataDir) ? "|index" : "|none";
    const auto note = [&](const SqlStatement &row) {
        for (int i = 0; i < row.columns(); ++i) {
            seen += '|';
            seen += row.bytes(i);
        }
    };
    bool images = false;
    // New and changed photos: the sidecar saves the token of the changes it has applied.
    const bool read = forEach(catalog, "SELECT MAX(rowid) FROM assets;", note)
        && forEach(catalog, "SELECT zone_name, sync_token, media_kinds_backfilled, media_kinds_backfill_rowid, edits_backfill_rowid "
                            "FROM sync_zones ORDER BY source_id, zone_name;", note)
        && forEach(catalog, "SELECT tier, COUNT(*), MAX(rowid) FROM cache_entries WHERE tier IN ('thumb', 'preview') "
                            "GROUP BY tier;", [&](const SqlStatement &row) { images = true; note(row); });
    // The frames of bursts with a tile: another one gets it when the top photo is deleted here, or a favorite (#29).
    forEach(catalog, "SELECT rowid FROM assets INDEXED BY idx_assets_burst "
                     "WHERE source_id = 'icloud' AND burst_id <> '' AND is_deleted = 0 AND is_hidden = 0;", note);
    // Whose reference pictures the worker looks at (its reference_crops), and which: they come after the photos of a sync.
    forEach(catalog, "SELECT person_id, merge_target, detection_type, full_name <> '' OR display_name <> '' FROM people "
                     "WHERE source_id = 'icloud' ORDER BY person_id;", note);
    forEach(catalog, "SELECT crop_id, person_id FROM face_crops WHERE source_id = 'icloud' AND cached ORDER BY crop_id;", [&](const SqlStatement &row) {
        note(row);
        seen += '|' + IndexReader::cropVersion(paths.cacheDir, row.text(0));
    });
    // And the faces confirmed in Apple Photos (asset_faces): few, and only names are made of them.
    forEach(catalog, "SELECT asset_id, n, person_id, not_person_id, center_x, center_y FROM asset_faces WHERE source_id = 'icloud' "
                     "ORDER BY asset_id, n;", note);
    out.fingerprint = QCryptographicHash::hash(seen, QCryptographicHash::Sha1).toHex() + '/';
    seen.clear();
    // Larger ones, also those the user opened, apart: they only matter while photos wait for one.
    forEach(catalog, "SELECT tier, COUNT(*), MAX(rowid) FROM cache_entries WHERE tier IN ('display', 'original') GROUP BY tier;", note);
    out.fingerprint += QCryptographicHash::hash(seen, QCryptographicHash::Sha1).toHex();
    forEach(catalog, QByteArray("SELECT SUM(size_bytes) FILTER (WHERE tier = 'thumb'), SUM(size_bytes) FILTER (WHERE tier IN ('preview', 'preview_source')), "
                                "SUM(size_bytes) FILTER (WHERE tier IN ('display', 'original', 'edited', 'video') AND last_access_epoch_ms > "
                                + QByteArray::number(kLongAgoMs) + ") FROM cache_entries;").constData(), [&](const SqlStatement &row) {
        out.thumbBytes = row.integer(0);
        out.previewBytes = row.integer(1);
        out.ownLargeBytes = row.integer(2);
    });
    out.photos = read && images
        && forEach(catalog, "SELECT 1 FROM assets WHERE source_id = 'icloud' AND is_deleted = 0 AND is_hidden = 0 LIMIT 1;",
                        [&](const SqlStatement &) { images = false; }) && !images;
    const QSettings settings(settingsPath(paths.dataDir), QSettings::IniFormat);
    out.settledLevel = settings.value(kSettledLevelKey, -1).toInt();
    out.waitingFor = settings.value(kWaitingKey).toString();
    const QByteArray settled = settings.value(kSettledKey).toByteArray();
    const qsizetype compared = out.waitingFor.isEmpty() ? out.fingerprint.indexOf('/') : out.fingerprint.size();
    out.settled = settled.left(compared) == out.fingerprint.left(compared);
    out.introduced = settings.value(kIntroducedKey).toBool();
    return out;
}

void AutoIndex::watch(IndexJob *job) {
    connect(job, &IndexJob::planChanged, this, &AutoIndex::planned);
    connect(job, &IndexJob::ended, this, &AutoIndex::ended);
    connect(job, &IndexJob::statusChanged, this, &AutoIndex::progressed);
    connect(job, &IndexJob::abandoned, this, [this] {
        if (m_stepping)
            waitFor(QStringLiteral("checking"));
    });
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
    m_waitingFor = QStringLiteral("checking");
    if (m_stepping) {
        // Unless the user just stopped it: that holds.
        m_restart = isInterrupting() || !m_host.job()->isStopping();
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

int AutoIndex::faceRoom() const {
    const CacheLimit limit = m_host.cacheLimit();
    // Thumbnails up to their share take room from the larger images; above it, only from each other.
    const qint64 growth = std::max<qint64>(0, limit.thumbCapBytes - m_look.thumbBytes);
    const qint64 room = limit.limitBytes - m_look.previewBytes - std::min(m_look.thumbBytes, limit.thumbCapBytes) - m_look.ownLargeBytes;
    if (growth == 0 || growth <= room)
        return indexworker::kFetchThumbnailsLimit;
    const qint64 fit = room / indexworker::kThumbnailBytes;
    return fit < kFewThumbnails ? 0 : int(std::min<qint64>(fit, indexworker::kFetchThumbnailsLimit));
}

bool AutoIndex::textRoom() const {
    const CacheLimit limit = m_host.cacheLimit();
    return limit.limitBytes - m_look.previewBytes - std::min(m_look.thumbBytes, limit.thumbCapBytes) - m_look.ownLargeBytes >= kLargeImageRoom;
}

int AutoIndex::reach() const {
    if (!downloadsPhotos() || m_noDownloads || !m_host.canDownload() || !m_facesAgain.hasExpired() || faceRoom() == 0)
        return Local;
    return !m_textAgain.hasExpired() || !textRoom() ? Thumbnails : Everything;
}

void AutoIndex::consider() {
    if (m_mode == QLatin1String("manual") || m_state == QLatin1String("stopped") || m_state == QLatin1String("failed")
        || m_whenAlone)
        return;
    if (m_busy) {
        m_again = true;
        return;
    }
    if (!m_host.mayRun())
        return;
    m_busy = true;
    m_noDownloads = false;
    m_lastStep.clear();
    begin();
}

void AutoIndex::doubt() {
    if (m_state == QLatin1String("idle") && !std::exchange(m_doubted, true)) {
        m_recheck = true;
        m_waitingFor = QStringLiteral("checking");
        emit changed();
        consider();
    }
}

void AutoIndex::cancel() {
    ++m_generation;
    m_again = false;
    m_localDone.clear();
    if (m_busy && !m_stepping)
        waitFor(QStringLiteral("checking"));
}

void AutoIndex::whenAlone(std::function<void()> then) {
    if (!m_host.takeOver) {
        then();
        return;
    }
    m_whenAlone = std::move(then);
    m_pool.start([this] {
        m_host.takeOver();
        QMetaObject::invokeMethod(this, [this] {
            if (const auto then = std::exchange(m_whenAlone, nullptr))
                then();
        }, Qt::QueuedConnection);
    });
}

QString AutoIndex::waitingFor(const Look &look, const QString &mode) {
    if (!look.photos || mode == QLatin1String("manual") || (look.settled && look.waitingFor.isEmpty()))
        return {};
    // What was remembered comes after what is so now.
    if (look.settled && mode == QLatin1String("local"))
        return QStringLiteral("setting");
    if (look.power == Power::Low)
        return QStringLiteral("battery");
    return look.settled && look.waitingFor != QLatin1String("setting") ? look.waitingFor : QStringLiteral("app");
}

bool AutoIndex::leavesWork(const QString &mode) {
    m_mode = mode; // also when this quits before it began
    if (mode == QLatin1String("manual") || m_state == QLatin1String("stopped") || m_state == QLatin1String("failed") || !m_host.mayRun())
        return false;
    m_look = look(m_host.paths, m_host.powerSupplies);
    // Never before the user was told what the first run downloads: the notice is the window's.
    return m_look.photos && m_look.power != Power::Low && (m_introduced || m_look.introduced)
        && !(m_look.settled && m_look.settledLevel >= reach());
}

void AutoIndex::resume() {
    if (m_mode == QLatin1String("manual") || isWorking())
        return;
    m_wanted = m_recheck = true;
    m_localDone.clear();
    m_facesAgain = m_textAgain = QDeadlineTimer();
    m_waitingFor = QStringLiteral("checking");
    setState(QStringLiteral("idle"));
    if (m_planning)
        return; // it goes on as wanted
    m_busy = false; // a look in flight doesn't know that yet: another one replaces it
    consider();
}

void AutoIndex::stop() {
    m_restart = m_batteryLow = m_newSpeed = false; // the user's word counts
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
    m_pool.start([this, generation = ++m_generation, paths = m_host.paths, supplies = m_host.powerSupplies] {
        if (m_host.takeOver)
            m_host.takeOver(); // one that was only starting before
        const Look seen = look(paths, supplies);
        QMetaObject::invokeMethod(this, [this, generation, seen] {
            if (m_busy && generation == m_generation)
                looked(seen);
        }, Qt::QueuedConnection);
    });
}

void AutoIndex::looked(const Look &look) {
    m_look = look;
    m_introduced |= look.introduced;
    if (!m_host.mayRun()) {
        waitFor(QStringLiteral("checking"));
        return;
    }
    if (!look.photos) {
        waitFor(QStringLiteral("photos"));
        return;
    }
    // Only before the first step: one can end without a trace in the fingerprint, and others remain.
    const QString waiting = waitingStill();
    const bool otherReason = waiting == QLatin1String("offline") && m_host.canDownload(); // no room, for one
    if (!m_recheck && m_lastStep.isEmpty() && look.settled && look.settledLevel >= reach() && !otherReason) {
        waitFor(waiting);
        return;
    }
    if (look.power == Power::Low && !m_wanted) {
        rest(QStringLiteral("battery"));
        return;
    }
    IndexJob *job = m_host.job();
    // The sheet's run, or its open plan: ended() or planned() goes on after it.
    if (job->isRunning() || (!job->plan().isEmpty() && job->kind() != QLatin1String("all"))) {
        waitFor(QStringLiteral("checking"));
        return;
    }
    m_planning = true;
    job->check(QStringLiteral("all"));
}

void AutoIndex::planned() {
    IndexJob *job = m_host.job();
    const QVariantMap plan = job->plan();
    if (!m_planning) {
        if (plan.isEmpty() && job->kind() != QLatin1String("all") && m_waitingFor == QLatin1String("checking"))
            consider(); // the sheet closed
        return;
    }
    if (job->kind() != QLatin1String("all") || plan.isEmpty()) { // the sheet opened, or the library goes
        waitFor(QStringLiteral("checking"));
        return;
    }
    if (!plan.value(QStringLiteral("ready")).toBool())
        return;
    m_planning = m_recheck = false;
    if (const QString problem = plan.value(QStringLiteral("problem")).toString(); !problem.isEmpty()) {
        rest(QStringLiteral("failed"), problem == QLatin1String("no-uv") ? QString() : tr("Couldn’t index your photos. See Diagnostics for details."));
        return;
    }
    const bool setup = plan.value(QStringLiteral("setup")).toBool();
    const int faces = plan.value(QStringLiteral("faces")).toInt(), text = plan.value(QStringLiteral("text")).toInt();
    if (setup && m_lastStep == QLatin1String("local")) { // it ended well, and nothing came of it
        rest(QStringLiteral("failed"), tr("Couldn’t index your photos. See Diagnostics for details."));
        return;
    }
    const bool downloads = downloadsPhotos() && !m_noDownloads && m_host.canDownload();
    const int wantFaces = downloads && m_facesAgain.hasExpired() && faceRoom() > 0 ? faces : 0;
    const int wantText = downloads && m_textAgain.hasExpired() && textRoom() ? text : 0;
    m_softwareBytes = setup ? plan.value(QStringLiteral("download")).toLongLong() : 0;
    m_gpuBytes = setup ? plan.value(QStringLiteral("gpuDownload")).toLongLong() : 0;
    m_textKnown = !setup && (!plan.value(QStringLiteral("local")).toBool() || plan.value(QStringLiteral("onlyLast")).toBool());
    m_photoBytes = !plan.contains(QStringLiteral("faces")) ? -1
        : (faceRoom() > 0 ? double(faces) * indexworker::kThumbnailBytes : 0)
            + (textRoom() ? double(text) * indexworker::kLargerImageBytes : 0);
    m_left = wantFaces + wantText;
    // What arrived while the photos here were looked at is looked at, too. What is left of the same
    // ones can't be read. Faces are named once, when nothing more is fetched: each fetch step can find more. The text
    // of photos not chosen for it comes then too.
    const bool local = plan.value(QStringLiteral("local")).toBool()
                       && !(plan.value(QStringLiteral("onlyLast")).toBool() && wantFaces + wantText > 0);
    if (setup || (local && m_localDone != m_look.fingerprint)) {
        step(QStringLiteral("local"), 0);
    } else if (wantFaces > 0) {
        step(QStringLiteral("faces"), std::min(wantFaces, faceRoom()));
    } else if (wantText > 0) {
        step(QStringLiteral("text"), std::min(wantText, indexworker::kFetchLimit));
    } else if (m_readsOn && plan.value(QStringLiteral("others")).toBool()) {
        // A build reads those for a while only (the worker's OTHERS_SECONDS). If the last one got none further, neither
        // would this one.
        step(QStringLiteral("local"), 0);
    } else {
        // Nothing left that can be done now: not asked again until something changes.
        const QString waiting = faces + text == 0 ? QString()
            : !downloadsPhotos()                  ? QStringLiteral("setting")
            : !downloads                          ? QStringLiteral("offline")
            : (faces > 0 && faceRoom() == 0) || (text > 0 && !textRoom()) ? QStringLiteral("room")
                                                  : QStringLiteral("downloads");
        // iCloud can't add to that. A photo here that couldn't be read does wait.
        const bool nothingWaits = faces + text == 0 && !plan.value(QStringLiteral("local")).toBool();
        m_pool.start([path = settingsPath(m_host.paths.dataDir), fingerprint = m_look.fingerprint,
                      level = nothingWaits ? int(Everything) : reach(), waiting] {
            QSettings settings(path, QSettings::IniFormat);
            settings.setValue(kSettledKey, fingerprint);
            settings.setValue(kSettledLevelKey, level);
            settings.setValue(kWaitingKey, waiting);
        });
        waitFor(waiting);
    }
}

void AutoIndex::step(const QString &kind, int fetch) {
    m_lastStep = kind;
    m_stepping = true;
    m_powerSeen.invalidate();
    m_gentle = m_look.power != Power::Mains;
    if (!m_host.job()->startStep(kind, fetch, m_gentle, m_onCpu)) {
        waitFor(QStringLiteral("checking"));
        return;
    }
    const bool introduce = !std::exchange(m_introduced, true);
    m_introducing |= introduce;
    m_pool.start([path = settingsPath(m_host.paths.dataDir), introduce] {
        QSettings settings(path, QSettings::IniFormat);
        if (introduce)
            settings.setValue(kIntroducedKey, true);
        settings.remove(kSettledKey); // it goes on after all, and may be interrupted
    });
    setState(QStringLiteral("working"));
}

// Of the running step. On a low battery it ends; plugged in or unplugged since, it goes on at the other speed,
// but not where that would only start a download over. No timer looks for that.
void AutoIndex::progressed() {
    if (!m_stepping || m_host.job()->isStopping()
        || (m_powerSeen.isValid() && !m_powerSeen.hasExpired(m_host.powerSeenMs)))
        return;
    m_powerSeen.start();
    m_pool.start([this, generation = m_generation, supplies = m_host.powerSupplies] {
        QMetaObject::invokeMethod(this, [this, generation, now = power(supplies)] {
            if (!m_stepping || generation != m_generation || m_host.job()->isStopping())
                return;
            m_batteryLow = now == Power::Low && !m_wanted;
            m_newSpeed = !m_batteryLow && (now != Power::Mains) != m_gentle && m_host.job()->heedsGentle();
            if (m_batteryLow || m_newSpeed)
                m_host.job()->stop(); // ended() goes on from there
        }, Qt::QueuedConnection);
    });
}

void AutoIndex::ended(const QString &message, bool failed) {
    IndexJob *job = m_host.job();
    if (!std::exchange(m_stepping, false)) { // the sheet's run
        if (m_mode != QLatin1String("manual") && job->wasStopped() && m_state != QLatin1String("failed"))
            rest(QStringLiteral("stopped"));
        else
            consider();
        return;
    }
    m_onCpu |= job->gaveUpOnGpu();
    const bool batteryLow = std::exchange(m_batteryLow, false);
    const bool newSpeed = std::exchange(m_newSpeed, false);
    if (std::exchange(m_restart, false)) {
        rest(m_mode == QLatin1String("manual") ? QStringLiteral("off") : QStringLiteral("idle"));
        consider();
        return;
    }
    if (newSpeed && job->wasStopped()) {
        m_lastStep.clear(); // it did not end by itself
        m_localDone.clear(); // what it read may need naming, as below
        m_recheck = true;
        begin();
        return;
    }
    if (job->wasStopped()) {
        rest(m_mode == QLatin1String("manual") ? QStringLiteral("off")
             : batteryLow                      ? QStringLiteral("battery") : QStringLiteral("stopped"));
        return;
    }
    if (job->errorCode() == QLatin1String("locked")) { // `chitra index` runs in a terminal: it does the work
        waitFor(QStringLiteral("terminal"));
        return;
    }
    if (failed && !job->succeeded()) {
        rest(QStringLiteral("failed"), message);
        return;
    }
    if (m_lastStep == QLatin1String("local")) {
        m_readsOn = job->readsOn(); // a step that fetches leaves those out, and changes nothing about it
        m_localDone = m_look.fingerprint;
        // These can follow one another for hours (#993). What was to be considered since is looked at now, also by
        // downloading again.
        if (std::exchange(m_again, false))
            m_noDownloads = false;
    } else if (failed && !job->isNotShareable()) // the connection, not the photos: it did what it could without them
        m_noDownloads = true;
    else if (job->photosRead() == 0) // iCloud has none, each failed, the cache dropped them unread, or the library's folder can't hold chitra-sync
        (m_lastStep == QLatin1String("faces") ? m_facesAgain : m_textAgain).setRemainingTime(m_host.downloadsAgainMs);
    if (m_lastStep != QLatin1String("local") && job->photosRead() > 0)
        m_localDone.clear(); // what it read may need naming, whether or not the library looks different
    begin();
}

void AutoIndex::rest(const QString &state, const QString &failure) {
    m_busy = false;
    m_planning = false;
    m_stepping = m_restart = m_batteryLow = m_newSpeed = false;
    m_wanted = m_onCpu = false;
    m_failure = failure;
    setState(state);
    if (std::exchange(m_again, false))
        consider();
}

QString AutoIndex::waitingStill() const {
    const QString before = m_waitingFor == QLatin1String("checking") ? m_look.waitingFor : m_waitingFor;
    if (!before.isEmpty() && !downloadsPhotos())
        return QStringLiteral("setting");
    return before == QLatin1String("setting") ? QStringLiteral("offline") : before;
}

void AutoIndex::waitFor(const QString &what) {
    m_waitingFor = what;
    rest(QStringLiteral("idle"));
}

} // namespace chitra
