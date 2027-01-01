#include "infopanel.h"

#include <QClipboard>
#include <QDateTime>
#include <QFileInfo>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QLocale>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>

#include <algorithm>
#include <cmath>

#include "basemap.h"
#include "exifreader.h"
#include "recorder.h"
#include "settingsstore.h"

// details keys
//   key           compositeKey of the photo described ("" for a selection summary)
//   multi         true for a selection summary
//   ready         the worker's part has arrived: with the drawer closed place and location, else all but years
//   dateText, timeText, offsetText   capture date/time in the capture's own timezone
//   addedText, filename, sizeText, formatText, durationText
//   isFavorite, isLivePhoto, isEdited, isVideo
//   library       "personal" | "shared" | "" (not an iCloud library photo)
//   day           local_day (yyyymmdd), or 0
//   place, latitude, longitude, gpsText
//   townsAround   [{name, size, x, y}] to name on the map, the largest first: size as MapLabel's, and pixels
//                 right of and below the photo at mapZoom
//   direction     the camera faced, in degrees clockwise from north
//   addedBy       [{name, me}] who added it to a Shared Library, nearly always one
//   people        [{id, name, picture, box}] from left to right; box {x, y, width, height} in shares of the
//                 picture, missing when that isn't what was looked at; boxAspect: width by height of what was
//   text, links   what the index read in it, and [{label, url}] in that
//   albums        [{source, id, name, picture, count}]
//   town, thatDay  the town searches find it by, and how many photos were taken there that day
//   years         other years with photos in the town, the newest last
//   camera, lens, aperture, shutter, iso, focal, bias   (EXIF; missing when unknown)
// selection summary: count, photos, videos, dateRange, places,
//   people, albums, cameras   [{id, source, name, picture, count}], the most common first

namespace chitra {

namespace {

const QString kOpenKey = QStringLiteral("ui/info_panel_open");
const QString kFileOpenKey = QStringLiteral("ui/info_file_open");

// What is read next: the photo on screen before its neighbours, and the other years after all of them.
constexpr int kShownFirst = 1, kReadAhead = 0, kYearsLast = -1;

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

QVariantList countsList(const QVector<InfoReader::Count> &counts) {
    QVariantList list;
    for (const InfoReader::Count &c : counts) {
        list.append(QVariantMap{{QStringLiteral("id"), c.id}, {QStringLiteral("source"), c.sourceId}, {QStringLiteral("name"), c.name},
                                {QStringLiteral("picture"), c.picture}, {QStringLiteral("count"), c.photos}});
    }
    return list;
}

} // namespace

InfoPanel::InfoPanel(const QString &dataDir, const QString &cacheDir, SettingsStore *settings, QObject *parent)
    : QObject(parent), m_reader(dataDir, cacheDir), m_settings(settings) {
    // One worker keeps lookups in request order; it exits when idle (no resident thread).
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(5000);
    m_open = m_settings->value(kOpenKey, false).toBool();
    m_fileOpen = m_settings->value(kFileOpenKey, false).toBool();
    if (qApp)
        qApp->installEventFilter(this);
}

InfoPanel::~InfoPanel() {
    if (qApp)
        qApp->removeEventFilter(this);
    ++m_fetchGeneration;
    ++m_selectionGeneration;
    ++m_yearsGeneration;
    m_pool.waitForDone();
}

void InfoPanel::setOpen(bool open) {
    if (m_open == open)
        return;
    m_open = open;
    emit openChanged();
}

void InfoPanel::setFileOpen(bool open) {
    if (m_fileOpen == open)
        return;
    m_fileOpen = open;
    m_settings->setValue(kFileOpenKey, open);
    emit fileOpenChanged();
}

void InfoPanel::persistOpen() {
    m_settings->setValue(kOpenKey, m_open.load());
}

void InfoPanel::setBasemap(Basemap *basemap) {
    if (!basemap) {
        forget();
        ++m_selectionGeneration;
        m_pool.waitForDone();
    }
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
        {QStringLiteral("day"), a.localDay},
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
    if (a.captureEpochMs != 0) {
        d.insert(QStringLiteral("dateText"), loc.toString(dt.date(), QLocale::LongFormat));
        d.insert(QStringLiteral("timeText"), loc.toString(dt.time(), QLocale::ShortFormat));
        d.insert(QStringLiteral("offsetText"), offsetText(a.tzOffsetSec));
    }
    if (a.addedEpochMs > 0 && std::abs(a.addedEpochMs - a.captureEpochMs) > 60 * 1000)
        d.insert(QStringLiteral("addedText"),
                 loc.toString(QDateTime::fromMSecsSinceEpoch(a.addedEpochMs).date(), QLocale::LongFormat));
    return d;
}

QVariantList InfoPanel::linksIn(const QString &text) {
    static const QRegularExpression address(
        QStringLiteral("\\b(?<web>https?://[^\\s<>\"“”«»{}|\\\\^`]+)"
                       "|(?<![\\w.%+-])(?<mail>[a-z0-9._%+-]{1,64}@(?:[a-z0-9-]{1,63}\\.){1,8}[a-z]{2,63})(?![\\w-])"),
        QRegularExpression::CaseInsensitiveOption);
    QVariantList links;
    QSet<QString> seen;
    for (auto it = address.globalMatch(text); it.hasNext() && links.size() < kLinks;) {
        const QRegularExpressionMatch match = it.next();
        QString label = match.captured(QStringLiteral("mail"));
        QUrl url;
        if (!label.isEmpty()) {
            url.setScheme(QStringLiteral("mailto"));
            url.setPath(label);
        } else {
            QString web = match.captured(QStringLiteral("web"));
            // The end of the sentence it stands in, not of the address.
            while (QStringLiteral(".,;:!?'’*…").contains(web.back()) || (web.endsWith(QLatin1Char(')')) && web.count(QLatin1Char(')')) > web.count(QLatin1Char('(')))
                   || (web.endsWith(QLatin1Char(']')) && web.count(QLatin1Char(']')) > web.count(QLatin1Char('['))))
                web.chop(1);
            url = QUrl(web, QUrl::StrictMode);
            // A name before the host is there to look like another host.
            if (!url.isValid() || !url.host().contains(QLatin1Char('.')) || !url.userInfo().isEmpty())
                continue;
            label = url.toString(QUrl::FullyEncoded);
        }
        const QString target = url.toString(QUrl::FullyEncoded);
        if (seen.contains(target))
            continue;
        seen.insert(target);
        links.append(QVariantMap{{QStringLiteral("label"), label}, {QStringLiteral("url"), target}});
    }
    return links;
}

QString InfoPanel::placeAt(double latitude, double longitude) const {
    Basemap *basemap = m_basemap.load();
    return basemap ? basemap->nearestPlaceName(latitude, longitude) : QString();
}

QVariantList InfoPanel::townsAround(double latitude, double longitude) const {
    // The largest map there is in the drawer. All of them, as on a smaller one the first may be out of view.
    constexpr double kWidth = 340, kHeight = 180;
    QVariantList towns;
    if (Basemap *basemap = m_basemap.load()) {
        for (const Basemap::TownOnMap &town : basemap->townsAround(latitude, longitude, kMapZoom, kWidth, kHeight))
            towns.append(QVariantMap{{QStringLiteral("name"), town.name}, {QStringLiteral("size"), town.sizeClass},
                                     {QStringLiteral("x"), town.x}, {QStringLiteral("y"), town.y}});
    }
    return towns;
}

InfoPanel::Fetched InfoPanel::fetch(const LightAsset &a, Library library, bool full, quint64 generation) {
    if (m_forgetPeople.exchange(false))
        m_reader.forgetPeople();
    m_reader.setStop([this, generation] { return generation != m_fetchGeneration.load(); });
    const InfoReader::Photo photo = m_reader.photo(a, library, full);
    Fetched f;
    f.full = full;
    f.hadThumbnail = photo.hadThumbnail;
    f.town = photo.town;
    QVariantMap &d = f.details;
    const auto put = [&d](const char *key, const QVariant &value) { d.insert(QLatin1String(key), value); };
    if (photo.latitude) {
        put("latitude", *photo.latitude);
        put("longitude", *photo.longitude);
        put("gpsText", gpsText(*photo.latitude, *photo.longitude));
        if (const QString place = placeAt(*photo.latitude, *photo.longitude); !place.isEmpty())
            put("place", place);
    }
    if (!full)
        return f;
    if (photo.latitude)
        put("townsAround", townsAround(*photo.latitude, *photo.longitude));
    if (photo.direction)
        put("direction", *photo.direction);
    if (!photo.addedBy.isEmpty()) {
        QVariantList members;
        for (const CatalogDb::Contributor &member : photo.addedBy)
            members.append(QVariantMap{{QStringLiteral("name"), member.name}, {QStringLiteral("me"), member.isMe}});
        put("addedBy", members);
    }
    if (!photo.town.isEmpty()) {
        put("town", photo.town);
        put("thatDay", photo.thatDay);
    }
    if (!photo.people.isEmpty()) {
        QVariantList people;
        for (const InfoReader::Person &p : photo.people) {
            QVariantMap person{{QStringLiteral("id"), p.id}, {QStringLiteral("name"), p.name}, {QStringLiteral("picture"), p.face}};
            if (!p.box.isEmpty())
                person.insert(QStringLiteral("box"), QVariantMap{{QStringLiteral("x"), p.box.x()}, {QStringLiteral("y"), p.box.y()},
                                                                 {QStringLiteral("width"), p.box.width()}, {QStringLiteral("height"), p.box.height()}});
            people.append(person);
        }
        put("people", people);
        put("boxAspect", photo.boxAspect);
    }
    if (!photo.text.isEmpty()) {
        put("text", photo.text);
        if (const QVariantList links = linksIn(photo.text); !links.isEmpty())
            put("links", links);
    }
    if (!photo.albums.isEmpty()) {
        QVariantList albums;
        for (const InfoReader::Album &album : photo.albums) {
            albums.append(QVariantMap{{QStringLiteral("source"), album.sourceId}, {QStringLiteral("id"), album.id},
                                      {QStringLiteral("name"), album.title}, {QStringLiteral("picture"), album.cover},
                                      {QStringLiteral("count"), album.count}});
        }
        put("albums", albums);
    }
    d.insert(exifMap(photo.exif));
    f.partial = !photo.problem.isEmpty();
    if (f.partial)
        rec::log(QStringLiteral("Info left out people and text: %1").arg(photo.problem));
    return f;
}

void InfoPanel::cachePut(const QString &key, const Fetched &f) {
    if (!m_fetched.contains(key))
        m_fetchOrder.push_back(key);
    m_fetched.insert(key, f);
    while (m_fetchOrder.size() > kCacheEntries)
        m_fetched.remove(m_fetchOrder.takeFirst());
}

bool InfoPanel::hasRead(const QString &key) const {
    const auto it = m_fetched.constFind(key);
    return it != m_fetched.cend() && ((it->full && !it->partial) || !m_open);
}

void InfoPanel::request(const LightAsset &a, int priority) {
    const QString key = a.compositeKey();
    // What is on its way may be less than is asked for now, or wait behind the neighbours of photos long passed.
    const QString readAhead = key + (m_open ? QLatin1Char('+') : QLatin1Char('-')), first = readAhead + QLatin1Char('!');
    if (hasRead(key) || m_inFlight.contains(first) || (priority == kReadAhead && m_inFlight.contains(readAhead)))
        return;
    const QString asked = priority == kReadAhead ? readAhead : first;
    m_inFlight.insert(asked);
    m_pool.start([this, a, key, asked, library = m_library, full = m_open.load(), generation = m_fetchGeneration.load(),
                  first = priority != kReadAhead, shown = m_shownGeneration.load()] {
        // `this` outlives the job: the destructor and setBasemap(nullptr) wait for the pool.
        if (generation != m_fetchGeneration.load())
            return; // still queued when something changed: a burst of changes reads the photo once
        if ((first && shown != m_shownGeneration.load()) || (full && !m_open)) { // passed, or the drawer closed
            QMetaObject::invokeMethod(this, [this, key, asked, generation] {
                if (generation != m_fetchGeneration.load())
                    return;
                m_inFlight.remove(asked);
                if (key == m_subjectKey) // shown again meanwhile
                    request(m_subject, kShownFirst);
            }, Qt::QueuedConnection);
            return;
        }
        const Fetched f = fetch(a, library, full, generation);
        QMetaObject::invokeMethod(this, [this, key, asked, f, generation] {
            if (generation != m_fetchGeneration.load())
                return; // read before the change; a new read is on its way if it is shown
            m_inFlight.remove(asked);
            onFetched(key, f);
        }, Qt::QueuedConnection);
    }, priority);
}

void InfoPanel::onFetched(const QString &key, const Fetched &f) {
    if (hasRead(key) && !f.full)
        return; // the drawer opened meanwhile
    cachePut(key, f);
    if (key != m_subjectKey)
        return;
    m_shown = f;
    publishSubject();
    requestYears();
}

// The photo's details as far as they are known.
void InfoPanel::publishSubject() {
    QVariantMap d = immediateDetails(m_subject);
    if (m_shown) {
        d.insert(m_shown->details);
        d.insert(QStringLiteral("ready"), m_shown->full || !m_open);
        if (QVariantList albums = d.value(QStringLiteral("albums")).toList(); m_albumCount && !albums.isEmpty()) {
            for (QVariant &entry : albums) {
                QVariantMap album = entry.toMap();
                const int count = m_albumCount(album.value(QStringLiteral("source")).toString(), album.value(QStringLiteral("id")).toString());
                if (count >= 0)
                    album.insert(QStringLiteral("count"), count);
                entry = album;
            }
            d.insert(QStringLiteral("albums"), albums);
        }
        QVariantList years;
        for (const int year : m_years.value(m_shown->town).years) {
            if (year != m_subject.localDay / 10000)
                years.append(year);
        }
        if (!years.isEmpty())
            d.insert(QStringLiteral("years"), years);
    }
    publish(std::move(d));
}

void InfoPanel::albumsCounted() {
    if (!m_subjectKey.isEmpty())
        publishSubject();
}

void InfoPanel::stopYears() {
    ++m_yearsGeneration;
    m_yearsAsked.clear();
}

void InfoPanel::requestYears() {
    const QString town = m_open && m_shown ? m_shown->town : QString();
    if (town == m_yearsAsked)
        return; // the same town again: let it finish
    ++m_yearsGeneration; // stops the last one's
    m_yearsAsked = town;
    if (town.isEmpty())
        return;
    m_pool.start([this, town, known = m_years.value(town), library = m_library, generation = m_yearsGeneration.load()] {
        const auto stopped = [this, generation] { return generation != m_yearsGeneration.load(); };
        if (stopped())
            return;
        m_reader.setStop(stopped);
        const std::optional<InfoReader::Years> years = m_reader.years(town, library, known);
        QMetaObject::invokeMethod(this, [this, town, years, stopped] {
            if (stopped())
                return;
            m_yearsAsked.clear();
            if (!years)
                return;
            m_years.insert(town, *years);
            if (m_shown && m_shown->town == town)
                publishSubject();
        }, Qt::QueuedConnection);
    }, kYearsLast);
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
    if (key != m_subjectKey) {
        ++m_shownGeneration;
        m_shown.reset();
    }
    m_subjectKey = key;
    m_subject = asset;
    if (auto it = m_fetched.constFind(key); it != m_fetched.constEnd()) {
        m_shown = *it;
        // Most recently used goes to the back of the LRU.
        m_fetchOrder.removeOne(key);
        m_fetchOrder.push_back(key);
    }
    publishSubject();
    if (hasRead(key)) {
        requestYears();
    } else {
        if (!m_shown)
            stopYears(); // the last photo's would keep this one's read waiting
        request(asset, kShownFirst);
    }
    for (const LightAsset &n : neighbours)
        request(n, kReadAhead);
}

void InfoPanel::thumbnailArrived(const QString &compositeKey) {
    const auto it = m_fetched.constFind(compositeKey);
    if (it == m_fetched.constEnd() || it->hadThumbnail || !it->full)
        return;
    m_fetched.remove(compositeKey);
    m_fetchOrder.removeOne(compositeKey);
    // The section fills in when the new read lands; what is shown stays until then.
    if (compositeKey == m_subjectKey)
        request(m_subject, kShownFirst);
}

void InfoPanel::forget(bool summary) {
    ++m_fetchGeneration;
    m_fetched.clear();
    m_fetchOrder.clear();
    m_inFlight.clear();
    if (summary)
        m_selectionHash = 0;
    m_forgetPeople = true;
    stopYears(); // those being read may be from before the change
    for (InfoReader::Years &years : m_years)
        years.revision = 0; // which doesn't move when photos get their town
}

void InfoPanel::setLibrary(Library library) {
    if (std::exchange(m_library, library) == library)
        return;
    m_years.clear();
    forget(false);
}

void InfoPanel::clearSubject() {
    ++m_selectionGeneration;
    ++m_shownGeneration;
    stopYears();
    m_subjectKey.clear();
    m_shown.reset();
    m_selectionHash = 0;
    m_selectionFirstDay = 0;
    m_selectionLastDay = 0;
    publish({});
}

void InfoPanel::reformatDates() {
    if (!m_subjectKey.isEmpty()) {
        publishSubject();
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
    m_shown.reset();
    ++m_shownGeneration;
    stopYears();
    size_t hash = qHash(photos.items.size());
    for (const GridAsset &a : photos.items) {
        const std::string_view source = photos.text.source(a), id = photos.text.field(a, GridText::AssetId);
        hash = qHashMulti(hash, QByteArrayView(source.data(), qsizetype(source.size())),
                          QByteArrayView(id.data(), qsizetype(id.size())), a.localDay);
    }
    hash = hash ? hash : 1;
    // Catalog refreshes during a sync re-send the same selection; keep its summary.
    const bool shown = m_details.value(QStringLiteral("multi")).toBool();
    if (hash == m_selectionHash && shown)
        return;
    // After forget() the same photos keep their summary until it is read again.
    const bool again = shown && m_selectionHash == 0 && hash == m_summarisedHash;
    m_selectionHash = m_summarisedHash = hash;
    const quint64 generation = ++m_selectionGeneration;
    int videos = 0;
    int first = 0, last = 0;
    for (const GridAsset &a : photos.items) {
        videos += a.isVideo() ? 1 : 0;
        if (a.localDay == 0) // no date
            continue;
        first = first == 0 ? a.localDay : std::min(first, a.localDay);
        last = std::max(last, a.localDay);
    }
    m_selectionFirstDay = first;
    m_selectionLastDay = last;
    QVariantMap known{
        {QStringLiteral("key"), QString()},
        {QStringLiteral("multi"), true},
        {QStringLiteral("ready"), false},
        {QStringLiteral("count"), photos.size()},
        {QStringLiteral("photos"), photos.size() - videos},
        {QStringLiteral("videos"), videos},
        {QStringLiteral("dateRange"), dayRangeText(first, last)},
    };
    if (!again)
        publish(known);

    m_pool.start([this, photos, known, generation]() mutable {
        const auto stopped = [this, generation] { return m_selectionGeneration.load() != generation; };
        if (stopped())
            return;
        if (m_forgetPeople.exchange(false))
            m_reader.forgetPeople();
        m_reader.setStop(stopped);
        const InfoReader::Summary summary = m_reader.summary(photos, [this](double lat, double lon) { return placeAt(lat, lon); });
        QStringList places;
        for (const InfoReader::Count &place : summary.places.mid(0, 3))
            places.append(place.name);
        if (summary.places.size() > 3)
            places.append(QStringLiteral("…"));
        known.insert(QStringLiteral("ready"), true);
        if (!places.isEmpty())
            known.insert(QStringLiteral("places"), places.join(QStringLiteral(", ")));
        known.insert(QStringLiteral("people"), countsList(summary.people));
        known.insert(QStringLiteral("albums"), countsList(summary.albums));
        known.insert(QStringLiteral("cameras"), countsList(summary.cameras));
        QMetaObject::invokeMethod(this, [this, stopped, known]() mutable {
            if (stopped())
                return;
            known.insert(QStringLiteral("dateRange"), dayRangeText(m_selectionFirstDay, m_selectionLastDay)); // the language may be another now
            publish(known);
        }, Qt::QueuedConnection);
    }, kShownFirst);
}

} // namespace chitra
