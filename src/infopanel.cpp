#include "infopanel.h"

#include <QClipboard>
#include <QDateTime>
#include <QFileInfo>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QLocale>
#include <QSet>

#include <algorithm>
#include <cmath>

#include "basemap.h"
#include "cachemanager.h"
#include "catalogdb.h"
#include "exifreader.h"
#include "settingsstore.h"

// details keys
//   key           compositeKey of the photo described ("" for a selection summary)
//   multi         true for a selection summary
//   ready         the worker's part (place, location, albums, camera) has arrived
//   dateText, timeText, offsetText   capture date/time in the capture's own timezone
//   addedText, filename, sizeText, formatText, durationText
//   isFavorite, isLivePhoto, isEdited, isVideo
//   library       "personal" | "shared" | "" (not an iCloud library photo)
//   place, latitude, longitude, gpsText, albums
//   camera, lens, aperture, shutter, iso, focal, bias   (EXIF; missing when unknown)
// selection summary: count, photos, videos, dateRange, places

namespace chitra {

namespace {

const QString kOpenKey = QStringLiteral("ui/info_panel_open");

qint64 nowMs() {
    return QDateTime::currentMSecsSinceEpoch();
}

// The days a selection spans, given as local_day (yyyymmdd where each photo was taken).
QString dayRangeText(int firstDay, int lastDay) {
    if (firstDay <= 0)
        return {};
    auto date = [](int day) { return QDate(day / 10000, day / 100 % 100, day % 100); };
    const QLocale loc;
    if (firstDay == lastDay)
        return loc.toString(date(firstDay), QLocale::LongFormat);
    return QStringLiteral("%1 – %2").arg(loc.toString(date(firstDay), QLocale::ShortFormat),
                                         loc.toString(date(lastDay), QLocale::ShortFormat));
}

QString formatName(const QString &filename) {
    const QString ext = QFileInfo(filename).suffix().toUpper();
    if (ext == QLatin1String("JPG"))
        return QStringLiteral("JPEG");
    if (ext == QLatin1String("MOV"))
        return QStringLiteral("QuickTime");
    return ext;
}

QString sizeText(const LightAsset &a) {
    if (a.width <= 0 || a.height <= 0)
        return {};
    QString s = QStringLiteral("%1 × %2").arg(a.width).arg(a.height);
    if (!a.isVideo()) {
        const double mp = double(a.width) * a.height / 1e6;
        s += QStringLiteral(" · %1 MP").arg(QLocale().toString(mp, 'f', mp >= 10 ? 0 : 1));
    }
    return s;
}

QVariantMap exifMap(const ExifInfo &e) {
    QVariantMap m;
    auto put = [&m](const char *key, const QString &v) {
        if (!v.isEmpty())
            m.insert(QLatin1String(key), v);
    };
    put("camera", e.cameraName());
    put("lens", e.lensName());
    put("aperture", e.apertureText());
    put("shutter", e.shutterText());
    put("iso", e.isoText());
    put("focal", e.focalText());
    put("bias", e.exposureBiasText());
    return m;
}

} // namespace

InfoPanel::InfoPanel(CatalogDb *db, CacheManager *cache, SettingsStore *settings, QObject *parent)
    : QObject(parent), m_db(db), m_cache(cache), m_settings(settings) {
    // One worker keeps lookups in request order; it exits when idle (no resident thread).
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(5000);
    m_open = m_settings->value(kOpenKey, false).toBool();
    if (qApp)
        qApp->installEventFilter(this);
}

InfoPanel::~InfoPanel() {
    if (qApp)
        qApp->removeEventFilter(this);
    m_pool.waitForDone();
}

void InfoPanel::setOpen(bool open) {
    if (m_open == open)
        return;
    m_open = open;
    emit openChanged();
}

void InfoPanel::persistOpen() {
    m_settings->setValue(kOpenKey, m_open);
}

void InfoPanel::setBasemap(Basemap *basemap) {
    if (!basemap)
        m_pool.waitForDone();
    m_basemap.store(basemap);
}

void InfoPanel::toggle() {
    setOpen(!m_open);
    persistOpen();
}

void InfoPanel::keyPressed() {
    m_keyDownAtMs = nowMs();
    m_openBeforeKey = m_open;
    setOpen(true);
}

void InfoPanel::keyReleased() {
    if (m_keyDownAtMs < 0)
        return;
    const bool held = nowMs() - m_keyDownAtMs >= m_peekHoldMs;
    m_keyDownAtMs = -1;
    // Tap: toggle. Hold: a peek, so leave the drawer as it was before the key went down.
    setOpen(held ? m_openBeforeKey : !m_openBeforeKey);
    persistOpen();
}

bool InfoPanel::eventFilter(QObject *watched, QEvent *event) {
    // The Shortcut that calls keyPressed() never sees the release, so watch for it here.
    if (event->type() == QEvent::KeyRelease && m_keyDownAtMs >= 0) {
        const auto *ke = static_cast<QKeyEvent *>(event);
        if (ke->key() == Qt::Key_I && !ke->isAutoRepeat())
            keyReleased();
    }
    return QObject::eventFilter(watched, event);
}

bool InfoPanel::copyCoordinates() const {
    const QVariant lat = m_details.value(QStringLiteral("latitude"));
    const QVariant lon = m_details.value(QStringLiteral("longitude"));
    if (!lat.isValid() || !lon.isValid())
        return false;
    // Decimal degrees paste straight into any map search box.
    QGuiApplication::clipboard()->setText(
        QStringLiteral("%1, %2").arg(lat.toDouble(), 0, 'f', 6).arg(lon.toDouble(), 0, 'f', 6));
    return true;
}

QString InfoPanel::gpsText(double lat, double lon) {
    // Hemisphere letters are the same in every UI language Chitra ships.
    return QStringLiteral("%1° %2, %3° %4")
        .arg(std::abs(lat), 0, 'f', 4)
        .arg(lat >= 0 ? QLatin1Char('N') : QLatin1Char('S'))
        .arg(std::abs(lon), 0, 'f', 4)
        .arg(lon >= 0 ? QLatin1Char('E') : QLatin1Char('W'));
}

QString InfoPanel::offsetText(int tzOffsetSec) {
    if (tzOffsetSec == 0)
        return QStringLiteral("GMT");
    const int mins = std::abs(tzOffsetSec) / 60;
    QString s = QStringLiteral("GMT%1%2").arg(tzOffsetSec > 0 ? QLatin1Char('+') : QChar(0x2212)).arg(mins / 60);
    if (mins % 60)
        s += QStringLiteral(":%1").arg(mins % 60, 2, 10, QLatin1Char('0'));
    return s;
}

QVariantMap InfoPanel::immediateDetails(const LightAsset &a) {
    const QLocale loc;
    const QDateTime dt = captureTime(a.captureEpochMs, a.tzOffsetSec);
    QVariantMap d{
        {QStringLiteral("key"), a.compositeKey()},
        {QStringLiteral("multi"), false},
        {QStringLiteral("ready"), false},
        {QStringLiteral("filename"), a.filename},
        {QStringLiteral("formatText"), formatName(a.filename)},
        {QStringLiteral("sizeText"), sizeText(a)},
        {QStringLiteral("durationText"), a.isVideo() ? videoDurationText(a.durationSec) : QString()},
        {QStringLiteral("isFavorite"), a.isFavorite()},
        {QStringLiteral("isLivePhoto"), a.isLivePhoto() && !a.isVideo()},
        {QStringLiteral("isEdited"), a.isEdited()},
        {QStringLiteral("isVideo"), a.isVideo()},
        {QStringLiteral("library"), a.sourceId == QLatin1String("icloud")
                                        ? (a.isShared() ? QStringLiteral("shared") : QStringLiteral("personal"))
                                        : QString()},
    };
    if (a.captureEpochMs > 0) {
        d.insert(QStringLiteral("dateText"), loc.toString(dt.date(), QLocale::LongFormat));
        d.insert(QStringLiteral("timeText"), loc.toString(dt.time(), QLocale::ShortFormat));
        d.insert(QStringLiteral("offsetText"), offsetText(a.tzOffsetSec));
    }
    if (a.addedEpochMs > 0 && std::abs(a.addedEpochMs - a.captureEpochMs) > 60 * 1000)
        d.insert(QStringLiteral("addedText"),
                 loc.toString(QDateTime::fromMSecsSinceEpoch(a.addedEpochMs).date(), QLocale::LongFormat));
    return d;
}

void InfoPanel::mergeFetched(QVariantMap &d, const Fetched &f) {
    d.insert(QStringLiteral("ready"), true);
    if (f.hasLocation) {
        d.insert(QStringLiteral("latitude"), f.latitude);
        d.insert(QStringLiteral("longitude"), f.longitude);
        d.insert(QStringLiteral("gpsText"), gpsText(f.latitude, f.longitude));
    }
    if (!f.place.isEmpty())
        d.insert(QStringLiteral("place"), f.place);
    if (f.albums.isEmpty())
        d.remove(QStringLiteral("albums")); // a read after the albums changed may find none
    else
        d.insert(QStringLiteral("albums"), f.albums.join(QStringLiteral(", ")));
    d.insert(f.exif);
}

InfoPanel::Fetched InfoPanel::fetch(const LightAsset &a) const {
    Fetched f;
    QString editedChecksum = a.editedChecksum;
    if (m_db) {
        const CatalogDb::AssetExtras x = m_db->loadAssetExtras(a.sourceId, a.assetId);
        if (x.found)
            editedChecksum = x.editedChecksum;
        f.albums = x.albumTitles;
        if (x.latitude && x.longitude && !(*x.latitude == 0 && *x.longitude == 0)) {
            f.hasLocation = true;
            f.latitude = *x.latitude;
            f.longitude = *x.longitude;
            if (Basemap *bm = m_basemap.load())
                f.place = bm->nearestPlaceName(f.latitude, f.longitude);
        }
    }
    if (m_cache && !a.isVideo()) {
        // Video posters carry no camera tags.
        const QString thumbKey = a.thumbChecksum.isEmpty() ? a.compositeKey() : a.thumbChecksum;
        const QString path = m_cache->lookupPath(thumbKey, CacheTier::Thumb, false);
        f.hadThumbnail = !path.isEmpty();
        ExifInfo e = ExifReader::readFile(path);
        if (!e.hasCamera()) {
            const QString displayKey = editedChecksum.isEmpty() ? a.compositeKey() : editedChecksum;
            e = ExifReader::readFile(m_cache->lookupPath(displayKey, CacheTier::Display, false));
        }
        f.exif = exifMap(e);
    }
    return f;
}

void InfoPanel::cachePut(const QString &key, const Fetched &f) {
    if (!m_fetched.contains(key))
        m_fetchOrder.push_back(key);
    m_fetched.insert(key, f);
    while (m_fetchOrder.size() > kCacheEntries)
        m_fetched.remove(m_fetchOrder.takeFirst());
}

void InfoPanel::request(const LightAsset &a) {
    const QString key = a.compositeKey();
    if (m_fetched.contains(key) || m_inFlight.contains(key))
        return;
    m_inFlight.insert(key);
    QPointer<InfoPanel> self(this);
    m_pool.start([self, this, a, key, generation = m_fetchGeneration.load()] {
        // `this` outlives the job: the destructor and setBasemap(nullptr) wait for the pool.
        if (generation != m_fetchGeneration.load())
            return; // still queued when the albums changed: a burst of changes reads the photo once
        const Fetched f = fetch(a);
        QMetaObject::invokeMethod(
            self.data(),
            [self, key, f, generation] {
                if (self)
                    self->onFetched(key, f, generation);
            },
            Qt::QueuedConnection);
    });
}

void InfoPanel::onFetched(const QString &key, const Fetched &f, quint64 generation) {
    if (generation != m_fetchGeneration.load())
        return; // read before the albums changed; a new read is on its way if it is shown
    m_inFlight.remove(key);
    cachePut(key, f);
    if (key != m_subjectKey || m_details.value(QStringLiteral("key")).toString() != key)
        return;
    QVariantMap d = m_details;
    mergeFetched(d, f);
    publish(std::move(d));
}

void InfoPanel::publish(QVariantMap details) {
    if (details == m_details)
        return;
    m_details = std::move(details);
    emit detailsChanged();
}

void InfoPanel::setSubject(const LightAsset &asset, const QVector<LightAsset> &neighbours, bool active) {
    if (!active) {
        clearSubject();
        return;
    }
    ++m_selectionGeneration;
    m_selectionHash = 0;
    m_selectionFirstDay = 0;
    m_selectionLastDay = 0;
    const QString key = asset.compositeKey();
    m_subjectKey = key;
    m_subject = asset;
    QVariantMap d = immediateDetails(asset);
    if (auto it = m_fetched.constFind(key); it != m_fetched.constEnd()) {
        mergeFetched(d, *it);
        // Most recently used goes to the back of the LRU.
        m_fetchOrder.removeOne(key);
        m_fetchOrder.push_back(key);
    } else {
        request(asset);
    }
    publish(std::move(d));
    for (const LightAsset &n : neighbours)
        request(n);
}

void InfoPanel::thumbnailArrived(const QString &compositeKey) {
    const auto it = m_fetched.constFind(compositeKey);
    if (it == m_fetched.constEnd() || it->hadThumbnail)
        return;
    m_fetched.remove(compositeKey);
    m_fetchOrder.removeOne(compositeKey);
    // The section fills in when the new read lands; what is shown stays until then.
    if (compositeKey == m_subjectKey)
        request(m_subject);
}

void InfoPanel::albumsChanged() {
    ++m_fetchGeneration;
    m_fetched.clear();
    m_fetchOrder.clear();
    m_inFlight.clear();
    // What is shown stays until the new read lands, as after a thumbnail arrives.
    if (!m_subjectKey.isEmpty())
        request(m_subject);
}

void InfoPanel::clearSubject() {
    ++m_selectionGeneration;
    m_subjectKey.clear();
    m_selectionHash = 0;
    m_selectionFirstDay = 0;
    m_selectionLastDay = 0;
    publish({});
}

void InfoPanel::reformatDates() {
    if (!m_subjectKey.isEmpty()) {
        // Preserve already-published fetched fields (place, EXIF, albums, ready) even if
        // thumbnailArrived() temporarily evicted m_subjectKey from m_fetched while refreshing.
        QVariantMap d = m_details;
        const QVariantMap fresh = immediateDetails(m_subject);
        for (const QLatin1String field : {QLatin1String("sizeText"), QLatin1String("dateText"),
                                          QLatin1String("timeText"), QLatin1String("offsetText"),
                                          QLatin1String("addedText")}) {
            if (fresh.contains(field))
                d.insert(field, fresh.value(field));
            else
                d.remove(field);
        }
        publish(std::move(d));
        return;
    }
    if (m_details.value(QStringLiteral("multi")).toBool() && m_selectionFirstDay > 0) {
        QVariantMap d = m_details;
        d.insert(QStringLiteral("dateRange"), dayRangeText(m_selectionFirstDay, m_selectionLastDay));
        publish(std::move(d));
    }
}

void InfoPanel::setSelection(const GridPhotos &photos) {
    m_subjectKey.clear();
    size_t hash = qHash(photos.items.size());
    for (const GridAsset &a : photos.items) {
        const std::string_view source = photos.text.source(a), id = photos.text.field(a, GridText::AssetId);
        hash = qHashMulti(hash, QByteArrayView(source.data(), qsizetype(source.size())),
                          QByteArrayView(id.data(), qsizetype(id.size())));
    }
    hash = hash ? hash : 1;
    // Catalog refreshes during a sync re-send the same selection; keep its summary.
    if (hash == m_selectionHash && m_details.value(QStringLiteral("multi")).toBool())
        return;
    m_selectionHash = hash;
    const quint64 generation = ++m_selectionGeneration;
    int videos = 0;
    int first = 0, last = 0;
    for (const GridAsset &a : photos.items) {
        videos += a.isVideo() ? 1 : 0;
        if (a.captureEpochMs <= 0)
            continue;
        first = first == 0 ? a.localDay : std::min(first, a.localDay);
        last = std::max(last, a.localDay);
    }
    m_selectionFirstDay = first;
    m_selectionLastDay = last;
    publish(QVariantMap{
        {QStringLiteral("key"), QString()},
        {QStringLiteral("multi"), true},
        {QStringLiteral("ready"), false},
        {QStringLiteral("count"), photos.size()},
        {QStringLiteral("photos"), photos.size() - videos},
        {QStringLiteral("videos"), videos},
        {QStringLiteral("dateRange"), dayRangeText(first, last)},
    });

    // Places covered: the three most common, read on the worker.
    QPointer<InfoPanel> self(this);
    m_pool.start([self, this, photos, generation] {
        QHash<QString, int> counts;
        Basemap *bm = m_basemap.load();
        for (int i = 0; i < photos.size(); ++i) {
            if (!m_db || !bm || m_selectionGeneration.load() != generation)
                break;
            const GridPhoto a = photos.photo(i);
            const CatalogDb::AssetExtras x = m_db->loadAssetExtras(a.sourceId(), a.assetId(), false);
            if (x.latitude && x.longitude && !(*x.latitude == 0 && *x.longitude == 0)) {
                const QString place = bm->nearestPlaceName(*x.latitude, *x.longitude);
                if (!place.isEmpty())
                    ++counts[place];
            }
        }
        QStringList places = counts.keys();
        std::sort(places.begin(), places.end(), [&counts](const QString &a, const QString &b) {
            return counts.value(a) != counts.value(b) ? counts.value(a) > counts.value(b) : a < b;
        });
        const bool more = places.size() > 3;
        places = places.mid(0, 3);
        QString text = places.join(QStringLiteral(", "));
        if (more)
            text += QStringLiteral(", …");
        QMetaObject::invokeMethod(
            self.data(),
            [self, generation, text] {
                if (!self || self->m_selectionGeneration.load() != generation)
                    return;
                QVariantMap d = self->m_details;
                d.insert(QStringLiteral("ready"), true);
                if (!text.isEmpty())
                    d.insert(QStringLiteral("places"), text);
                self->publish(std::move(d));
            },
            Qt::QueuedConnection);
    });
}

} // namespace chitra
